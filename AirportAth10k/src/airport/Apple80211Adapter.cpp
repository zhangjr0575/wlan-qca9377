// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Apple80211Adapter.hpp"
#include <Airport/apple80211_var.h>

namespace Ath10kCore {

namespace {

uint32_t appendIe(uint8_t *dst, uint32_t capacity, uint32_t offset,
                  uint8_t id, const uint8_t *data, uint8_t length) {
    if (!data || !length || offset + 2u + length > capacity) return offset;
    dst[offset++] = id;
    dst[offset++] = length;
    copyBytes(dst + offset, data, length);
    return offset + length;
}

} // namespace

uint32_t channelFlags(const BssEntry &bss, bool venturaFlags) {
    uint32_t flags = bss.fiveGhz ? APPLE80211_C_FLAG_5GHZ : APPLE80211_C_FLAG_2GHZ;
    flags |= APPLE80211_C_FLAG_ACTIVE;
    if (venturaFlags) {
        flags |= APPLE80211_C_FLAG_20MHZ;
        return flags;
    }
    if (bss.dfs) flags |= APPLE80211_C_FLAG_DFS;
    switch (bss.width) {
        case 80: flags |= APPLE80211_C_FLAG_80MHZ; break;
        case 40: flags |= APPLE80211_C_FLAG_40MHZ; break;
        default: flags |= APPLE80211_C_FLAG_20MHZ; break;
    }
    return flags;
}

void fillScanResult(const BssEntry &bss, apple80211_scan_result *result,
                    uint32_t ageMs, bool venturaFlags) {
    if (!result) return;
    zeroBytes(result, sizeof(*result));
    result->version = APPLE80211_VERSION;
    result->asr_channel.version = APPLE80211_VERSION;
    result->asr_channel.channel = bss.channel;
    result->asr_channel.flags = channelFlags(bss, venturaFlags);

    result->asr_noise = -95;
    result->asr_snr = bss.snr;
    result->asr_rssi = bss.rssiDbm;
    result->asr_beacon_int = static_cast<int16_t>(bss.beaconInterval);
    result->asr_cap = static_cast<int16_t>(bss.capability);
    copyBytes(result->asr_bssid, bss.bssid.bytes, 6);

    result->asr_nrates = bss.rateCount > APPLE80211_MAX_RATES
                             ? APPLE80211_MAX_RATES
                             : bss.rateCount;
    for (uint8_t i = 0; i < result->asr_nrates; ++i)
        result->asr_rates[i] = bss.rates[i];

    result->asr_ssid_len = bss.ssidLength > APPLE80211_MAX_SSID_LEN
                               ? APPLE80211_MAX_SSID_LEN
                               : bss.ssidLength;
    if (result->asr_ssid_len) copyBytes(result->asr_ssid, bss.ssid, result->asr_ssid_len);
    result->asr_age = ageMs;

    uint32_t offset = 0;
    const uint32_t capacity = sizeof(result->asr_ie_data);
    const uint8_t rsnLength = bss.rsnLength > 255
                                  ? 255
                                  : static_cast<uint8_t>(bss.rsnLength);
    offset = appendIe(result->asr_ie_data, capacity, offset, 48,
                      bss.rsnIe, rsnLength);
    offset = appendIe(result->asr_ie_data, capacity, offset, 45,
                      bss.htCap, static_cast<uint8_t>(sizeof(bss.htCap)));
    offset = appendIe(result->asr_ie_data, capacity, offset, 61,
                      bss.htOp, static_cast<uint8_t>(sizeof(bss.htOp)));
    offset = appendIe(result->asr_ie_data, capacity, offset, 191,
                      bss.vhtCap, static_cast<uint8_t>(sizeof(bss.vhtCap)));
    offset = appendIe(result->asr_ie_data, capacity, offset, 192,
                      bss.vhtOp, static_cast<uint8_t>(sizeof(bss.vhtOp)));
    result->asr_ie_len = static_cast<int16_t>(offset);
}

} // namespace Ath10kCore
