// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// BssEntry → apple80211_scan_result。只依赖 IO80211 头文件，不碰 net80211。

#pragma once

#include <Airport/Apple80211.h>
#include "Ath10kTypes.hpp"

namespace Ath10kCore {

// venturaFlags=true 时只输出 Ventura+ 接受的 2/5GHz + ACTIVE + 20MHz 组合，
// 避免 Wi-Fi 列表不刷新。
void fillScanResult(const BssEntry &bss, apple80211_scan_result *result,
                    uint32_t ageMs, bool venturaFlags);

// 单独暴露，便于单元/ABI 检查。
uint32_t channelFlags(const BssEntry &bss, bool venturaFlags);

} // namespace Ath10kCore
