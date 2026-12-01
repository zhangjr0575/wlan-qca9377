// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kRegisters.hpp"
#include "Ath10kBmiCodec.hpp"

using namespace Ath10kCore;

void testHalRegisters() {
    CHECK_EQ(Reg::ceBase(0), 0x00034400u);
    CHECK_EQ(Reg::ceBase(1), 0x00034800u);
    CHECK_EQ(Reg::ceBase(7), 0x00036000u);
    CHECK_EQ(Reg::ceRingNext(8191, 8192), 0u);
    CHECK_EQ(Reg::ceRingNext(0, 16), 1u);
    CHECK_EQ(Reg::watermarkValue(0, 512), 512u);
    CHECK_EQ(Reg::watermarkValue(0, 8192), 8192u);
    CHECK_EQ(Reg::chipIdOffset(), 0x000008f0u);
    CHECK_EQ(Reg::chipRevision(0x00000100u), 1u);
    CHECK_EQ(Reg::chipRevision(0x00000a00u), 10u);
    CHECK_EQ(Reg::rtcStateValue(0xffffffffu), 7u);
    CHECK_EQ(Reg::socWakeOffset(), 0x00080004u);
    CHECK_EQ(Reg::globalResetOffset(), 0x00080008u);

    CHECK_EQ(Reg::kCeHostConfig[0].srcEntries, 16u);
    CHECK_EQ(Reg::kCeHostConfig[1].dstEntries, 512u);
    CHECK_EQ(Reg::kCeHostConfig[2].dstEntries, 128u);
    CHECK_EQ(Reg::kCeHostConfig[3].srcEntries, 32u);
    CHECK_EQ(Reg::kCeHostConfig[4].srcEntries, 8192u);
    CHECK_EQ(Reg::kCeHostConfig[5].srcEntries, 0u);
    CHECK_EQ(Reg::kCeHostConfig[7].poll, true);

    Reg::CeDescriptor desc{0x12345678u, 0x100u, Reg::kCeDescriptorFlagsAnonymous};
    CHECK_EQ(sizeof(desc), 8u);
    CHECK_EQ(desc.flags, 0xfffcu);
}

void testBmiCodec() {
    uint8_t buf[256];
    zeroBytes(buf, sizeof(buf));

    CHECK_EQ(Bmi::buildGetTargetInfo(buf, sizeof(buf)), 4u);
    CHECK_EQ(readLe32(buf), Bmi::kGetTargetInfo);
    CHECK_EQ(Bmi::buildDone(buf, sizeof(buf)), 4u);
    CHECK_EQ(readLe32(buf), Bmi::kDone);

    CHECK_EQ(Bmi::buildExecute(buf, sizeof(buf), 0x1234, 0), 12u);
    CHECK_EQ(readLe32(buf), Bmi::kExecute);
    CHECK_EQ(readLe32(buf + 4), 0x1234u);
    CHECK_EQ(readLe32(buf + 8), 0u);

    CHECK_EQ(Bmi::buildLzStreamStart(buf, sizeof(buf), 0x1234), 8u);
    CHECK_EQ(readLe32(buf), Bmi::kLzStreamStart);
    CHECK_EQ(readLe32(buf + 4), 0x1234u);

    CHECK_EQ(Bmi::buildReadMemory(buf, sizeof(buf), 0x00401000, 8124), 12u);
    CHECK_EQ(readLe32(buf), Bmi::kReadMemory);
    CHECK_EQ(readLe32(buf + 4), 0x00401000u);
    CHECK_EQ(readLe32(buf + 8), 8124u);
    CHECK_EQ(Bmi::buildReadMemory(buf, sizeof(buf), 0xfffff000u, 0x2000), 0u);

    uint8_t data[300];
    for (unsigned i = 0; i < sizeof(data); ++i) data[i] = static_cast<uint8_t>(i);
    uint32_t consumed = 0;
    CHECK_EQ(Bmi::buildWriteMemory(buf, sizeof(buf), 0x00401000, data,
                                   sizeof(data), consumed), 256u);
    CHECK_EQ(consumed, 244u);
    CHECK_EQ(readLe32(buf), Bmi::kWriteMemory);
    CHECK_EQ(readLe32(buf + 4), 0x00401000u);
    CHECK_EQ(readLe32(buf + 8), 244u);
    CHECK_EQ(buf[12], 0);
    CHECK_EQ(buf[255], 243);

    CHECK_EQ(Bmi::buildWriteMemory(buf, sizeof(buf), 0x00401002, data, 16, consumed), 0u);
    CHECK_EQ(Bmi::buildWriteMemory(buf, sizeof(buf), 0xfffffff0u, data, 32, consumed), 0u);

    CHECK_EQ(Bmi::buildLzData(buf, sizeof(buf), data, 248, consumed), 256u);
    CHECK_EQ(consumed, 248u);
    CHECK_EQ(readLe32(buf), Bmi::kLzData);
    CHECK_EQ(readLe32(buf + 4), 248u);
    CHECK_EQ(buf[8], 0);
    CHECK_EQ(buf[255], 247);
    CHECK_EQ(Bmi::buildLzData(buf, sizeof(buf), data, 250, consumed), 0u);

    // GET_TARGET_INFO 响应
    uint8_t response[12];
    writeLe32(response, 12);
    writeLe32(response + 4, 0x05020001u);
    writeLe32(response + 8, 8);
    auto parsed = Bmi::parseGetTargetInfo(response, sizeof(response));
    CHECK(parsed.valid);
    CHECK_EQ(parsed.info.length, 12u);
    CHECK_EQ(parsed.info.version, 0x05020001u);
    CHECK_EQ(parsed.info.type, 8u);
    CHECK(Bmi::targetInfoValid(parsed.info));

    writeLe32(response, 16);
    parsed = Bmi::parseGetTargetInfo(response, sizeof(response));
    CHECK(!parsed.valid);
    CHECK_EQ(parsed.error[0], 'b');

    writeLe32(response, 12);
    writeLe32(response + 8, 9);
    parsed = Bmi::parseGetTargetInfo(response, sizeof(response));
    CHECK(!parsed.valid);

    writeLe32(response + 8, 8);
    writeLe32(response + 4, 0x05020002u);
    parsed = Bmi::parseGetTargetInfo(response, sizeof(response));
    CHECK(!parsed.valid);

    CHECK(!Bmi::otpResultAccepted(1, false));
    CHECK(Bmi::otpResultAccepted(1, true));
    CHECK(Bmi::otpResultAccepted(0, false));
}
