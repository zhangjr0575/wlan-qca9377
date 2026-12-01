// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// BMI 引导事务层：只负责命令序列/分块/响应校验，
// 通过 BmiTransport 与真实 CE 或宿主 mock 交互。

#pragma once

#include "Ath10kBmiCodec.hpp"
#include "Ath10kFirmware.hpp"

namespace Ath10kCore {

class BmiTransport {
public:
    virtual ~BmiTransport() = default;
    // request/response 均为已经过 HTC/CE 的 BMI 原始命令；
    // responseCapacity 是缓冲区大小，responseLength 输入/输出。
    virtual bool exchange(const uint8_t *request, uint32_t requestLength,
                          uint8_t *response, uint32_t &responseLength) = 0;
    // 无响应的 BMI 命令（WRITE_MEMORY / LZ_DATA / LZ_STREAM_START / DONE）。
    virtual bool send(const uint8_t *request, uint32_t requestLength) = 0;
};

class BmiBoot {
public:
    BmiBoot(BmiTransport &transport, const FirmwareProfile &profile)
        : transport_(transport), profile_(profile) {}

    bool getTargetInfo(Bmi::TargetInfo &out);
    bool readMemory(uint32_t address, uint8_t *out, uint32_t length);
    bool writeMemory(uint32_t address, const uint8_t *data, uint32_t length);
    bool execute(uint32_t address, uint32_t parameter, uint32_t &result);
    bool configureBootHostInterest(uint16_t deviceId);
    bool finishBootHostInterest(uint16_t deviceId, uint32_t boardAddress);
    bool uploadBoard(uint32_t address);
    bool uploadOtp();
    bool uploadFirmware();
    bool verifyFirmwareSamples(uint32_t sampleBytes = 32);
    bool verifyFirmwareFull(uint32_t &readbackBytes);

    // hi_board_data / hi_board_data_initialized（0x00400854/58）。
    bool readBoardData(uint32_t &boardAddress, bool &initialized);

    const char *lastError() const { return lastError_; }

private:
    bool exchange(const uint8_t *request, uint32_t requestLength,
                  uint8_t *response, uint32_t &responseLength);

    BmiTransport &transport_;
    FirmwareProfile profile_;
    const char *lastError_ = "not-run";
};

} // namespace Ath10kCore
