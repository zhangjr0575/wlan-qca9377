// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kBssParser.hpp"
#include "Ath10kEndian.hpp"
#include "Ath10kSecurity.hpp"

namespace Ath10kCore {

namespace {

constexpr uint32_t kManagementHeader = 24;
constexpr uint32_t kBeaconFixed = 12;
constexpr uint32_t kBeaconMin = kManagementHeader + kBeaconFixed;

inline bool sameBand(uint16_t a, uint16_t b) {
    return (a <= 14) == (b <= 14);
}

} // namespace

uint16_t channelFromFrequency(uint32_t frequency) {
    if (frequency >= 2412 && frequency <= 2472) {
        return static_cast<uint16_t>((frequency - 2407) / 5);
    }
    if (frequency == 2484) return 14;
    if (frequency >= 5000 && frequency <= 5900) {
        return static_cast<uint16_t>((frequency - 5000) / 5);
    }
    return 0;
}

const char *parseBeaconOrProbe(const uint8_t *frame, uint32_t length,
                               uint16_t rxChannel, int16_t snr,
                               BssEntry &out) {
    out = BssEntry{};
    if (!frame || length < kBeaconMin) return "short-frame";

    const uint16_t fc = readLe16(frame);
    if ((fc & 0x0c) != 0) return "not-management";
    const uint8_t subtype = static_cast<uint8_t>((fc >> 4) & 0x0f);
    if (subtype != 8 && subtype != 5) return "not-beacon-or-probe";

    // addr1=DA, addr2=SA, addr3=BSSID
    out.bssid = macFrom(frame + 16);
    if (out.bssid.isZero() || out.bssid.isMulticast()) return "bad-bssid";

    out.beaconInterval = readLe16(frame + 32);
    out.capability = readLe16(frame + 34);
    out.rxChannel = rxChannel;
    out.rssiDbm = static_cast<int16_t>(snr - 95);
    out.lastSeenMs = 0;

    uint16_t dsChannel = 0;
    uint16_t htPrimary = 0;
    uint8_t htSecondary = 0;
    uint8_t vhtWidthCode = 0;
    uint16_t vhtCenter = 0;

    uint32_t pos = kBeaconMin;
    while (pos + 2 <= length) {
        const uint8_t id = frame[pos];
        const uint8_t ieLen = frame[pos + 1];
        const uint8_t *ie = frame + pos + 2;
        if (pos + 2u + ieLen > length) return "truncated-ie";
        pos += 2u + ieLen;

        switch (id) {
            case 0: // SSID
                if (ieLen > kMaxSsidLength) return "bad-ssid";
                out.ssidLength = ieLen;
                if (ieLen) copyBytes(out.ssid, ie, ieLen);
                out.hidden = (ieLen == 0);
                break;
            case 1:   // Supported rates
            case 50:  // Extended supported rates
                for (uint8_t i = 0; i < ieLen && out.rateCount < sizeof(out.rates); ++i) {
                    const uint8_t rate = ie[i] & 0x7fu;
                    if (rate) out.rates[out.rateCount++] = rate;
                }
                break;
            case 3: // DS Parameter Set
                if (ieLen != 1) return "bad-ds";
                dsChannel = ie[0];
                break;
            case 48: // RSN：保存完整 IE（id+len+payload），供 security 解析。
                if (static_cast<uint32_t>(ieLen) + 2 > sizeof(out.rsnIe))
                    return "rsn-too-long";
                out.rsnIe[0] = 48;
                out.rsnIe[1] = ieLen;
                copyBytes(out.rsnIe + 2, ie, ieLen);
                out.rsnLength = static_cast<uint16_t>(ieLen + 2);
                break;
            case 45: // HT Capabilities
                if (ieLen == sizeof(out.htCap)) copyBytes(out.htCap, ie, ieLen);
                break;
            case 61: // HT Operation
                if (ieLen == sizeof(out.htOp)) {
                    copyBytes(out.htOp, ie, ieLen);
                    htPrimary = ie[0];
                    htSecondary = static_cast<uint8_t>(ie[1] & 0x03);
                }
                break;
            case 191: // VHT Capabilities
                if (ieLen == sizeof(out.vhtCap)) copyBytes(out.vhtCap, ie, ieLen);
                break;
            case 192: // VHT Operation
                if (ieLen == sizeof(out.vhtOp)) {
                    copyBytes(out.vhtOp, ie, ieLen);
                    vhtWidthCode = static_cast<uint8_t>(ie[0] & 0x03);
                    vhtCenter = channelFromFrequency(5000u + 5u * ie[1]);
                }
                break;
            default:
                break;
        }
    }
    if (pos != length) return "ie-tail";

    // 信道选择：HT op → DS → rxChannel；5GHz 的 DS 参数不再整帧拒绝。
    if (htPrimary) {
        if (!sameBand(htPrimary, rxChannel)) return "ht-band-mismatch";
        if (dsChannel && htPrimary != dsChannel) return "ds-ht-conflict";
        out.channel = htPrimary;
    } else if (dsChannel) {
        out.channel = sameBand(dsChannel, rxChannel) ? dsChannel : rxChannel;
    } else {
        out.channel = rxChannel;
    }
    out.fiveGhz = out.channel > 14;
    out.centerChannel = out.channel;
    out.width = 20;

    if (htSecondary == 1) {
        out.width = 40;
        out.centerChannel = static_cast<uint16_t>(out.channel + 2);
    } else if (htSecondary == 3) {
        out.width = 40;
        out.centerChannel = static_cast<uint16_t>(out.channel - 2);
    }
    if (vhtWidthCode == 1 && vhtCenter) {
        out.width = 80;
        out.centerChannel = vhtCenter;
    } else if (vhtWidthCode == 2 && vhtCenter) {
        out.width = 160;
        out.centerChannel = vhtCenter;
    }

    if (out.rsnLength) {
        out.supportsWPA2 = AthSecurity::supportsWPA2(out.rsnIe, out.rsnLength);
        out.supportsTkipGroup =
            AthSecurity::wpa2GroupCipher(out.rsnIe, out.rsnLength) == AthSecurity::cipherTKIP;
        out.supportsCCMP = out.supportsWPA2;
    }
    return nullptr;
}

} // namespace Ath10kCore
