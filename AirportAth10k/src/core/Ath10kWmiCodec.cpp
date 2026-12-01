// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kWmiCodec.hpp"

namespace Ath10kCore {
namespace Wmi {

namespace {

inline void writeChannelPower(uint8_t *reg0, uint8_t *reg1, uint8_t halfDbm) {
    write32(reg0, (static_cast<uint32_t>(halfDbm) << 8) |
                  (static_cast<uint32_t>(halfDbm) << 16));
    write32(reg1, static_cast<uint32_t>(halfDbm) << 8);
}

inline uint8_t defaultPowerHalfDbm() { return 20; } // 10 dBm 保守上限

} // namespace

uint32_t buildEcho(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                   uint8_t sequence, uint32_t cookie) {
    if (!f || capacity < 20 || endpoint == 0 || endpoint == 0xff) return 0;
    zeroBytes(f, 20);
    beginFrame(f, endpoint, sequence, kCmdEcho, 12);
    writeTlv(f + 12, 4, kTagEcho);
    write32(f + 16, cookie);
    return 20;
}

uint32_t buildVdevCreate(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &mac) {
    if (!f || capacity < 36 || endpoint == 0 || endpoint == 0xff) return 0;
    if (mac.isZero() || mac.isMulticast()) return 0;
    zeroBytes(f, 36);
    beginFrame(f, endpoint, sequence, kCmdVdevCreate, 28);
    writeTlv(f + 12, 20, kTagVdevCreate);
    write32(f + 20, 2); // type = STA
    copyBytes(f + 28, mac.bytes, 6);
    return 36;
}

uint32_t buildVdevDelete(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, uint32_t vdevId) {
    if (!f || capacity < 20 || endpoint == 0 || endpoint == 0xff) return 0;
    zeroBytes(f, 20);
    beginFrame(f, endpoint, sequence, kCmdVdevDelete, 12);
    writeTlv(f + 12, 4, kTagVdevDelete);
    write32(f + 16, vdevId);
    return 20;
}

uint32_t buildScanChanList(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                           uint8_t sequence, const uint16_t *channels,
                           uint32_t count) {
    if (!f || !channels || count == 0 || count > kScanPlanCount ||
        endpoint == 0 || endpoint == 0xff) return 0;
    const uint32_t frameBytes = 24 + 28 * count;
    if (capacity < frameBytes) return 0;
    zeroBytes(f, frameBytes);
    beginFrame(f, endpoint, sequence, kCmdScanChanList, frameBytes - 8);
    writeTlv(f + 12, 4, kTagScanChanList);
    write32(f + 16, count);
    writeTlv(f + 20, static_cast<uint16_t>(28 * count), kTagEmpty);
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t channel = channels[i];
        const uint32_t freq = frequencyForChannel(channel);
        if (!freq) return 0;
        uint8_t *ch = f + 24 + 28 * i;
        write16(ch, 24);
        write16(ch + 2, kTagScanChannel);
        write32(ch + 4, freq);
        write32(ch + 8, freq);
        uint32_t flags = freq < 3000 ? 0x81u : (channelNeedsDfs(channel) ? 0x480u : 0x80u);
        write32(ch + 16, flags);
        writeChannelPower(ch + 20, ch + 24, defaultPowerHalfDbm());
    }
    return frameBytes;
}

uint32_t buildStartScan(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                        uint8_t sequence, const uint16_t *channels,
                        uint32_t count, bool fast) {
    if (!f || !channels || count == 0 || count > 64 ||
        endpoint == 0 || endpoint == 0xff) return 0;
    const uint32_t frameBytes = 140 + 4 * count;
    if (capacity < frameBytes) return 0;
    zeroBytes(f, frameBytes);
    beginFrame(f, endpoint, sequence, kCmdStartScan, frameBytes - 8);
    writeTlv(f + 12, 100, kTagStartScan);

    const uint32_t dwell = fast ? kScanFastDwellMs : kScanDwellMs;
    const uint32_t fixed[15] = {
        kScanIdBase, kScanRequestor, 0, 1, kScanEventMask,
        dwell, 50, 50, 500, 0, 0, 0, kScanFirmwareMs, 5, kScanFilter
    };
    for (uint32_t i = 0; i < 15; ++i) write32(f + 16 + 4 * i, fixed[i]);
    write32(f + 80, count); // num_channels
    write32(f + 84, 1);     // num_bssids

    write16(f + 116, static_cast<uint16_t>(4 * count));
    write16(f + 118, 16);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t freq = frequencyForChannel(channels[i]);
        if (!freq) return 0;
        write32(f + 120 + 4 * i, freq);
    }

    const uint32_t tail = 120 + 4 * count;
    write16(f + tail + 2, 19);
    write16(f + tail + 4, 8);
    write16(f + tail + 6, 19);
    for (uint32_t i = 0; i < 6; ++i) f[tail + 8 + i] = 0xff;
    write16(f + tail + 18, 17);
    return frameBytes;
}

uint32_t buildStopScan(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                       uint8_t sequence, uint32_t scanId) {
    if (!f || capacity < 32 || endpoint == 0 || endpoint == 0xff) return 0;
    zeroBytes(f, 32);
    beginFrame(f, endpoint, sequence, kCmdStopScan, 24);
    writeTlv(f + 12, 16, kTagStopScan);
    write32(f + 16, kScanRequestor);
    write32(f + 20, scanId);
    return 32;
}

uint32_t buildVdevStart(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                        uint8_t sequence, const uint8_t *ssid,
                        uint8_t ssidLength, uint16_t channel,
                        uint16_t centerChannel, uint16_t beaconInterval,
                        uint16_t dtimPeriod, uint32_t phyMode,
                        uint8_t txPowerHalfDbm) {
    if (!f || capacity < 120 || endpoint == 0 || endpoint == 0xff) return 0;
    if (!ssid || ssidLength == 0 || ssidLength > kMaxSsidLength) return 0;
    const uint32_t primaryFreq = frequencyForChannel(channel);
    const uint32_t center = centerChannel ? centerChannel : channel;
    // 80MHz 中心信道（42/58/106/122/138/155）不在 kScanPlan 中，按公式换算。
    const uint32_t centerFreq = frequencyForChannel(center)
                                    ? frequencyForChannel(center)
                                    : (channel > 14 ? 5000u + 5u * center
                                                    : 2407u + 5u * center);
    if (!primaryFreq || !centerFreq) return 0;

    zeroBytes(f, 120);
    beginFrame(f, endpoint, sequence, kCmdVdevStart, 112);
    writeTlv(f + 12, 72, kTagVdevStart);

    uint8_t *p = f + 16;
    write32(p + 8, beaconInterval);
    write32(p + 12, dtimPeriod ? dtimPeriod : 1);
    write32(p + 20, ssidLength);
    copyBytes(p + 24, ssid, ssidLength);

    writeTlv(f + 88, 24, kTagChannel);
    write32(f + 92, primaryFreq);
    write32(f + 96, centerFreq);
    write32(f + 104, phyMode);
    writeChannelPower(f + 108, f + 112,
                      txPowerHalfDbm ? txPowerHalfDbm : defaultPowerHalfDbm());
    writeTlv(f + 116, 0, kTagEmpty);
    return 120;
}

uint32_t buildPeerCreate(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &bssid) {
    if (!f || capacity < 32 || endpoint == 0 || endpoint == 0xff) return 0;
    if (bssid.isZero() || bssid.isMulticast()) return 0;
    zeroBytes(f, 32);
    beginFrame(f, endpoint, sequence, kCmdPeerCreate, 24);
    writeTlv(f + 12, 16, kTagPeerCreate);
    copyBytes(f + 20, bssid.bytes, 6);
    return 32;
}

uint32_t buildPeerAuthorize(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                            uint8_t sequence, const MacAddress &bssid) {
    if (!f || capacity < 36 || endpoint == 0 || endpoint == 0xff) return 0;
    if (bssid.isZero() || bssid.isMulticast()) return 0;
    zeroBytes(f, 36);
    beginFrame(f, endpoint, sequence, kCmdPeerSetParam, 28);
    writeTlv(f + 12, 20, kTagPeerSetParam);
    copyBytes(f + 20, bssid.bytes, 6);
    write32(f + 28, 3); // param = AUTHORIZE
    write32(f + 32, 1);
    return 36;
}

uint32_t buildVdevUp(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                     uint8_t sequence, uint16_t aid, const MacAddress &bssid) {
    if (!f || capacity < 32 || endpoint == 0 || endpoint == 0xff) return 0;
    zeroBytes(f, 32);
    beginFrame(f, endpoint, sequence, kCmdVdevUp, 24);
    writeTlv(f + 12, 16, kTagVdevUp);
    write32(f + 20, aid);
    copyBytes(f + 24, bssid.bytes, 6);
    return 32;
}

uint32_t buildInstallKey(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                         uint8_t sequence, const MacAddress &bssid,
                         KeyType type, uint8_t cipher, uint8_t keyIndex,
                         const uint8_t *key, uint32_t keyLength,
                         const uint8_t *rsc, uint32_t rscLength) {
    if (!f || !key || endpoint == 0 || endpoint == 0xff) return 0;
    if (type != KeyType::Pairwise && type != KeyType::Group) return 0;
    if (keyLength != 16 && keyLength != 32) return 0;
    if (type == KeyType::Pairwise && keyLength != 16) return 0; // TKIP pairwise 不支持
    if (cipher != kCipherCcmp && cipher != kCipherTkip) return 0;
    if (type == KeyType::Pairwise && cipher != kCipherCcmp) return 0;
    if (type == KeyType::Group && cipher == kCipherTkip && keyLength != 32) return 0;
    if (type == KeyType::Group && cipher == kCipherCcmp && keyLength != 16) return 0;
    if (rscLength > 6 || (rscLength && !rsc)) return 0;

    const bool group = type == KeyType::Group;
    const uint32_t frameBytes = 112 + keyLength;
    if (capacity < frameBytes) return 0;

    zeroBytes(f, frameBytes);
    beginFrame(f, endpoint, sequence, kCmdInstallKey, frameBytes - 8);
    writeTlv(f + 12, 92, kTagInstallKey);

    uint8_t *p = f + 16;
    copyBytes(p + 4, bssid.bytes, 6);
    write32(p + 12, group ? keyIndex : 0);
    write32(p + 16, group ? 1 : 0);
    write32(p + 20, cipher);
    write32(p + 80, keyLength);
    if (group && cipher == kCipherTkip) {
        write32(p + 84, 8); // MIC key length
        write32(p + 88, 8);
    }
    if (group && rsc) {
        for (uint32_t i = 0; i < rscLength && i < 6; ++i) p[24 + i] = rsc[i];
    }

    writeTlv(f + 108, static_cast<uint16_t>(keyLength), kTagKeyData);
    copyBytes(f + 112, key, keyLength);

    // TKIP 组密钥：Michael MIC key 在 802.11 描述符与固件期望的顺序相反。
    // 与 Ath10kMac 的修复保持一致；否则 DHCP/ARP 广播会 MIC 失败。
    if (group && cipher == kCipherTkip) {
        for (uint32_t i = 0; i < 8; ++i) {
            const uint8_t tmp = f[112 + 16 + i];
            f[112 + 16 + i] = f[112 + 24 + i];
            f[112 + 24 + i] = tmp;
        }
    }
    return frameBytes;
}

ReadyEvent parseReadyEvent(const uint8_t *wmi, uint32_t length,
                           const uint32_t *expectedAbi) {
    ReadyEvent out{};
    if (!wmi || length < 8) {
        out.error = "short-event";
        return out;
    }
    const uint32_t eventId = readLe32(wmi) & 0x00ffffffu;
    // Ath10kMac parseWMIBootstrapEvent: event 1 = SERVICE_READY (TLV 32);
    // event 3 = SERVICE_AVAILABLE. Keep event 2/tag 35 for firmware variants.
    if (eventId != 0x000001u && eventId != 0x000002u && eventId != 0x000003u) {
        out.error = "unexpected-event";
        return out;
    }
    if (eventId == 0x000003u) {
        out.error = "service-available";
        return out;
    }
    if (eventId == 0x000001u) {
        bool ready = false;
        uint32_t pos = 4;
        while (pos + 4 <= length) {
            const uint16_t len = readLe16(wmi + pos);
            const uint16_t tag = readLe16(wmi + pos + 2);
            pos += 4;
            if (len > length - pos) { out.error = "truncated-tlv"; return out; }
            if (tag == 32) {
                if (len < 104) { out.error = "short-ready"; return out; }
                ready = true;
                break;
            }
            pos += len;
        }
        if (!ready) { out.error = "ready-missing"; return out; }
        out.valid = true;
        out.status = 0;
        out.error = "ok";
        return out;
    }
    bool found = false;
    uint32_t pos = 4;
    while (pos + 4 <= length) {
        const uint16_t len = readLe16(wmi + pos);
        const uint16_t tag = readLe16(wmi + pos + 2);
        pos += 4;
        if (len > length - pos) {
            out.error = "truncated-tlv";
            return out;
        }
        if (tag == 35) {
            if (found) {
                out.error = "duplicate-ready";
                return out;
            }
            if (len < 36) {
                out.error = "short-ready";
                return out;
            }
            if (expectedAbi) {
                // Linux ath10k deliberately does not require ABI word 1 (53).
                for (uint32_t i = 0; i < 6; ++i) {
                    if (i == 1) continue;
                    if (readLe32(wmi + pos + i * 4) != expectedAbi[i]) {
                        out.error = "abi-mismatch";
                        return out;
                    }
                }
            }
            copyBytes(out.mac.bytes, wmi + pos + 24, 6);
            out.status = readLe32(wmi + pos + 32);
            found = true;
        }
        pos += len;
    }
    if (pos != length) {
        out.error = "tlv-tail";
        return out;
    }
    if (!found) {
        out.error = "ready-missing";
        return out;
    }
    if (out.status != 0) {
        out.error = "firmware-rejected";
        return out;
    }
    out.valid = true;
    out.error = "ok";
    return out;
}


} // namespace Wmi
} // namespace Ath10kCore
namespace Ath10kCore {
namespace Wmi {

uint32_t buildInit(uint8_t *f, uint32_t capacity, uint8_t endpoint,
                   uint8_t sequence, uint32_t rfChains,
                   const uint32_t *serviceBitmap,
                   const HostMemoryChunk *chunks, uint32_t chunkCount) {
    if (!f || endpoint == 0 || endpoint == 0xff) return 0;
    if (rfChains < 1 || rfChains > 3) return 0;
    if (chunkCount > kInitMaxHostMemory || (chunkCount && !chunks)) return 0;
    const uint32_t frameBytes = kInitFrameBytes + 20 * chunkCount;
    if (capacity < frameBytes) return 0;

    for (uint32_t i = 0; i < chunkCount; ++i) {
        const HostMemoryChunk &c = chunks[i];
        if (!c.id || !c.address || (c.address & 3u) || !c.bytes) return 0;
        if (static_cast<uint64_t>(c.address) + c.bytes > 0x100000000ull) return 0;
        for (uint32_t j = 0; j < i; ++j) {
            const HostMemoryChunk &o = chunks[j];
            if (static_cast<uint64_t>(c.address) <
                    static_cast<uint64_t>(o.address) + o.bytes &&
                static_cast<uint64_t>(o.address) <
                    static_cast<uint64_t>(c.address) + c.bytes) {
                return 0;
            }
        }
    }

    zeroBytes(f, frameBytes);
    beginFrame(f, endpoint, sequence, kCmdInit, frameBytes - 8);

    writeTlv(f + 12, 28, kTagInitAbi);
    for (uint32_t i = 0; i < 6; ++i) write32(f + 16 + 4 * i, kInitHostAbi[i]);
    write32(f + 40, chunkCount);

    writeTlv(f + 44, 176, kTagInitParams);
    // Linux TLV 默认值（QCA6174/QCA9377）。cfg[7]/[8] 是 TX/RX chain mask。
    uint32_t cfg[44] = {
        4, 33, 0, 0, 2, 66, 16, 7, 7, 100, 100, 100, 40, 1, 4, 4, 4, 8,
        0, 0, 0, 1024, 32, 0, 0, 0, 0, 2, 1056, 2, 1, 32, 2, 5, 22, 6,
        0, 1, 1, 0, 0, 0, 0, 0
    };
    const uint32_t chains = rfChains < 3 ? rfChains : 3;
    cfg[7] = cfg[8] = (1u << chains) - 1u;
    if (serviceBitmap && (serviceBitmap[65 / 4] & (1u << (65 % 4)))) {
        cfg[2] = cfg[3] = 4;
    }
    for (uint32_t i = 0; i < 44; ++i) write32(f + 48 + 4 * i, cfg[i]);

    writeTlv(f + 224, static_cast<uint16_t>(20 * chunkCount), kTagHostMemoryArray);
    for (uint32_t i = 0; i < chunkCount; ++i) {
        uint8_t *record = f + 228 + 20 * i;
        writeTlv(record, 16, kTagHostMemory);
        write32(record + 4, chunks[i].id);
        write32(record + 8, chunks[i].address);
        write32(record + 12, chunks[i].bytes);
    }
    return frameBytes;
}

ScanEvent parseScanEvent(const uint8_t *wmi, uint32_t length,
                         uint32_t expectedRequestId, uint32_t expectedScanId) {
    ScanEvent out{};
    if (!wmi || length < 8) {
        out.error = "short-event";
        return out;
    }
    if ((readLe32(wmi) & 0x00ffffffu) != 0x003001u) {
        out.error = "unexpected-event";
        return out;
    }
    uint32_t pos = 4;
    bool found = false;
    while (pos + 4 <= length) {
        const uint16_t len = readLe16(wmi + pos);
        const uint16_t tag = readLe16(wmi + pos + 2);
        pos += 4;
        if (len > length - pos) {
            out.error = "truncated-tlv";
            return out;
        }
        if (tag == 36) {
            if (found) {
                out.error = "duplicate-scan-event";
                return out;
            }
            if (len != 24 && len != 28) {
                out.error = "bad-scan-event-size";
                return out;
            }
            out.type = readLe32(wmi + pos);
            out.reason = readLe32(wmi + pos + 4);
            out.frequency = readLe32(wmi + pos + 8);
            out.requestId = readLe32(wmi + pos + 12);
            out.scanId = readLe32(wmi + pos + 16);
            if (readLe32(wmi + pos + 20) != 0) {
                out.error = "bad-scan-event-tail";
                return out;
            }
            found = true;
        }
        pos += len;
    }
    if (pos != length) {
        out.error = "tlv-tail";
        return out;
    }
    if (!found) {
        out.error = "scan-event-missing";
        return out;
    }
    if (out.requestId != expectedRequestId || out.scanId != expectedScanId) {
        out.error = "scan-id-mismatch";
        return out;
    }
    if (!out.type || (out.type & (out.type - 1u)) || out.type > 256u) {
        out.error = "bad-scan-type";
        return out;
    }
    out.started = out.type == 1u;
    out.terminal = out.type == 2u || out.type == 16u ||
                   out.type == 32u || out.type == 64u;
    if (out.terminal) {
        out.failed = out.type != 2u || out.reason != 0u;
    }
    out.valid = true;
    out.error = "ok";
    return out;
}

} // namespace Wmi
} // namespace Ath10kCore
