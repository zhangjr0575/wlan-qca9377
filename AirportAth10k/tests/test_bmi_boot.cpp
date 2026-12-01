// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kBmiBoot.hpp"
#include <map>

using namespace Ath10kCore;

namespace {

struct MockTransport : BmiTransport {
    uint32_t lastCommand = 0;
    uint32_t lastAddress = 0;
    uint32_t lastLength = 0;
    uint32_t writes = 0;
    uint32_t reads = 0;
    uint8_t board[8124] = {0};
    uint8_t boardInit = 0;
    uint32_t boardAddress = 0x00401fc0u;
    uint32_t bootApp = 0, bootOption = 0, bootHostBE = 0xffffffffu;
    uint32_t bootFwSwap = 0xffffffffu, bootPciId = 0;
    std::map<uint32_t, uint8_t> firmwareMemory;

    bool send(const uint8_t *request, uint32_t requestLength) override {
        if (!request || requestLength < 4) return false;
        lastCommand = readLe32(request);
        if (lastCommand == Bmi::kWriteMemory) {
            lastAddress = readLe32(request + 4);
            lastLength = readLe32(request + 8);
            if (lastAddress == 0x00400800u) {
                bootApp = readLe32(request + 12);
            } else if (lastAddress == 0x00400810u) {
                bootOption = readLe32(request + 12);
            } else if (lastAddress == 0x00400844u) {
                bootHostBE = readLe32(request + 12);
            } else if (lastAddress == 0x00400904u) {
                bootFwSwap = readLe32(request + 12);
            } else if (lastAddress == 0x004008bcu) {
                bootPciId = readLe32(request + 12);
            } else if (lastAddress >= 0x000a0000u &&
                       !(lastAddress >= 0x00401000u && lastAddress < 0x00404000u)) {
                for (uint32_t i = 0; i < lastLength; ++i)
                    firmwareMemory[lastAddress + i] = request[12 + i];
            }
            const uint32_t offset = lastAddress - 0x00401fc0u;
            if (lastAddress == 0x00400858u) {
                boardInit = request[12];
            } else if (offset < sizeof(board)) {
                const uint32_t copy = lastLength <= sizeof(board) - offset
                                          ? lastLength
                                          : static_cast<uint32_t>(sizeof(board) - offset);
                copyBytes(board + offset, request + 12, copy);
            }
            ++writes;
            return true;
        }
        if (lastCommand == Bmi::kLzStreamStart ||
            lastCommand == Bmi::kLzData) {
            ++writes;
            return true;
        }
        return false;
    }

    bool exchange(const uint8_t *request, uint32_t requestLength,
                  uint8_t *response, uint32_t &responseLength) override {
        if (!request || requestLength < 4 || !response || !responseLength) return false;
        lastCommand = readLe32(request);
        if (lastCommand == Bmi::kGetTargetInfo) {
            if (responseLength < 12) return false;
            zeroBytes(response, 12);
            writeLe32(response, 12);
            writeLe32(response + 4, 0x05020001u);
            writeLe32(response + 8, 8);
            responseLength = 12;
            return true;
        }
        if (lastCommand == Bmi::kReadMemory) {
            lastAddress = readLe32(request + 4);
            lastLength = readLe32(request + 8);
            if (responseLength < lastLength) return false;
            zeroBytes(response, lastLength);
            if (lastAddress == 0x00400854u) {
                writeLe32(response, boardAddress);
                if (lastLength >= 8) writeLe32(response + 4, boardInit);
            } else if (lastAddress == 0x00400858u) {
                response[0] = boardInit;
            } else if (lastAddress == 0x00400800u) {
                writeLe32(response, bootApp);
            } else if (lastAddress == 0x00400810u) {
                writeLe32(response, bootOption);
            } else if (lastAddress == 0x00400844u) {
                writeLe32(response, bootHostBE);
            } else if (lastAddress == 0x00400904u) {
                writeLe32(response, bootFwSwap);
            } else if (lastAddress == 0x004008bcu) {
                writeLe32(response, bootPciId);
            } else if (firmwareMemory.count(lastAddress)) {
                for (uint32_t i = 0; i < lastLength; ++i)
                    response[i] = firmwareMemory[lastAddress + i];
            } else {
                const uint32_t offset = lastAddress - 0x00401fc0u;
                if (offset < sizeof(board)) {
                    const uint32_t copy = lastLength <= sizeof(board) - offset
                                              ? lastLength
                                              : static_cast<uint32_t>(sizeof(board) - offset);
                    copyBytes(response, board + offset, copy);
                }
            }
            responseLength = lastLength;
            ++reads;
            return true;
        }
        if (lastCommand == Bmi::kExecute) {
            if (responseLength < 4) return false;
            writeLe32(response, 0);
            responseLength = 4;
            return true;
        }
        return false;
    }
};

} // namespace

void testBmiBoot() {
    MockTransport transport;
    FirmwareProfile profile{};
    BmiBoot boot(transport, profile);
    Bmi::TargetInfo info{};
    CHECK(boot.getTargetInfo(info));
    CHECK_EQ(info.version, 0x05020001u);
    CHECK_EQ(info.type, 8u);

    uint8_t memory[300];
    for (unsigned i = 0; i < sizeof(memory); ++i) memory[i] = static_cast<uint8_t>(i);
    CHECK(boot.writeMemory(0x00100000, memory, sizeof(memory)));
    CHECK_EQ(transport.writes, 2u);
    uint8_t large[20000];
    for (unsigned i = 0; i < sizeof(large); ++i) large[i] = static_cast<uint8_t>(i);
    transport.writes = 0;
    CHECK(boot.writeMemory(0x00200000, large, sizeof(large)));
    CHECK_EQ(transport.writes, 82u);
    CHECK_EQ(transport.lastCommand, Bmi::kWriteMemory);

    transport.boardAddress = 0x00401fc0u;
    transport.boardInit = 1;
    uint32_t readAddress = 0;
    bool initialized = false;
    CHECK(boot.readBoardData(readAddress, initialized));
    CHECK_EQ(readAddress, 0x00401fc0u);
    CHECK(initialized);
    CHECK_EQ(transport.reads, 1u);

    uint32_t result = 0xffffffffu;
    CHECK(boot.execute(0x1234, 0, result));
    CHECK_EQ(result, 0u);

    CHECK(!boot.readMemory(0x1002, memory, 4));
    CHECK(boot.writeMemory(0x1000, memory, 3));
    CHECK(!boot.writeMemory(0x1002, memory, 3));

    uint8_t board[8124];
    uint8_t otp[24193];
    uint8_t firmware[1027];
    for (unsigned i = 0; i < sizeof(board); ++i) board[i] = static_cast<uint8_t>(i);
    for (unsigned i = 0; i < sizeof(otp); ++i) otp[i] = static_cast<uint8_t>(i * 7);
    for (unsigned i = 0; i < sizeof(firmware); ++i) firmware[i] = static_cast<uint8_t>(0x80 + i);
    FirmwareProfile upload{};
    upload.device = 0x0042;
    upload.subvendor = 0x144d;
    upload.subdevice = 0x4133;
    upload.chipRevision = 1;
    upload.targetVersion = kQca9377TargetVersion;
    upload.targetType = kQca9377TargetType;
    upload.targetInfoLength = 12;
    upload.board = board;
    upload.boardSize = sizeof(board);
    upload.otp = otp;
    upload.otpSize = sizeof(otp);
    upload.otpIgnoreResult = true;
    upload.firmware = firmware;
    upload.firmwareSize = sizeof(firmware);
    const FirmwareSegment segs[] = {{0x00980000u, 0x0000u, 0x0403u}};
    upload.segments = segs;
    upload.segmentCount = 1;
    upload.entryAddress = 0x00980010u;
    BmiBoot boot2(transport, upload);
    CHECK(boot2.configureBootHostInterest(0x0042));
    CHECK_EQ(transport.bootApp, 2u);
    CHECK_EQ(transport.bootOption, 0x2208u);
    CHECK_EQ(transport.bootHostBE, 0u);
    CHECK_EQ(transport.bootFwSwap, 0u);
    CHECK_EQ(transport.bootPciId, 0x0042u);
    CHECK_EQ(boot2.lastError()[0], 'o'); // ok
    CHECK(boot2.uploadBoard(0x00401fc0u));
    CHECK_EQ(transport.boardInit, 1u);
    CHECK(boot2.finishBootHostInterest(0x0042, 0x00401fc0u));
    CHECK(boot2.uploadOtp());
    CHECK(boot2.uploadFirmware());
    // LZ 路径由 mock 的 GET_TARGET_INFO 确认；读回校验单独用 BMI_WRITE_MEMORY
    // 填充 mock 内存后验证，避免要求 mock 实现 target 侧 LZ 解压。
    CHECK(boot2.writeMemory(0x00980000u, firmware, sizeof(firmware)));
    CHECK(boot2.verifyFirmwareSamples());
    CHECK(!boot2.uploadBoard(0x00400000u));
    FirmwareProfile bad = upload;
    const FirmwareSegment badSegs[] = {{0x00980000u, 0x1000u, 0x200u}};
    bad.segments = badSegs;
    BmiBoot boot3(transport, bad);
    CHECK(!boot3.uploadFirmware());
}
