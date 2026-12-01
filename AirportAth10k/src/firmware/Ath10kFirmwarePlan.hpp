// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 把段表/OTP 拆成 BMI WRITE_MEMORY / LZ_DATA 事务。纯函数，宿主可测。

#pragma once

#include "Ath10kFirmware.hpp"
#include "Ath10kBmiCodec.hpp"

namespace Ath10kCore {

struct BmiWrite {
    uint32_t targetAddress = 0;
    uint32_t sourceOffset = 0;
    uint32_t length = 0;
};

// 每个事务最多 Bmi::kWritePayloadBytes（244）字节，且 4 字节对齐。
// 返回事务数；capacity 不足或段非法时返回 0 并设置 error。
uint32_t planSegmentWrites(const FirmwareSegment *segments, uint32_t count,
                           BmiWrite *out, uint32_t capacity,
                           const char **error);

// OTP LZ 流按 248 字节分块；总长必须是 4 的倍数。
// 返回块数；capacity 不足/长度非法返回 0。
uint32_t planLzChunks(uint32_t otpBytes, uint32_t *outChunkBytes,
                      uint32_t capacity, const char **error);

} // namespace Ath10kCore
