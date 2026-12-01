// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 802.11 beacon / probe response → BssEntry 解析。
// 纯函数，可在宿主机测试；布局参考 Ath10kMac/src/kext/Ath10kBSS.hpp。

#pragma once

#include "Ath10kTypes.hpp"

namespace Ath10kCore {

// 解析一帧 beacon(0x80) 或 probe response(0x50)。
// snr 来自 WMI MGMT_RX；rssi 使用 Linux 约定 snr-95。
// 返回 nullptr 表示成功；否则返回错误码字符串。
const char *parseBeaconOrProbe(const uint8_t *frame, uint32_t length,
                               uint16_t rxChannel, int16_t snr,
                               BssEntry &out);

// 从 VHT Operation 的 center frequency 换算 channel；无效返回 0。
uint16_t channelFromFrequency(uint32_t frequency);

} // namespace Ath10kCore
