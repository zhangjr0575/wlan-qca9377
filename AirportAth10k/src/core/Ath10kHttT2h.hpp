// SPDX-License-Identifier: GPL-3.0-or-later
// HTT T2H 消息的纯函数解析（M3 状态机第一步）。
#pragma once
#include "Ath10kEndian.hpp"
#include "Ath10kTypes.hpp"
namespace Ath10kCore {
struct HttPeerMapEvent {
    bool valid = false;
    uint16_t peerId = 0;
    uint8_t vdevId = 0;
    MacAddress bssid{};
};
inline HttPeerMapEvent parseHttPeerMap(const uint8_t *f, uint32_t bytes,
                                       uint8_t endpoint) {
    HttPeerMapEvent out{};
    if (!f || bytes < 20 || f[0] != endpoint) return out;
    if (f[8] != 3) return out; // HTT_T2H_MSG_TYPE_PEER_MAP
    out.peerId = readLe16(f + 10);
    out.vdevId = f[9];
    out.bssid = macFrom(f + 12);
    out.valid = !out.bssid.isZero();
    return out;
}
} // namespace Ath10kCore
