// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kFirmwarePlan.hpp"

namespace Ath10kCore {

uint32_t planSegmentWrites(const FirmwareSegment *segments, uint32_t count,
                           BmiWrite *out, uint32_t capacity,
                           const char **error) {
    if (error) *error = "ok";
    if (!segments || !count || !out || !capacity) {
        if (error) *error = "invalid-argument";
        return 0;
    }
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const FirmwareSegment &s = segments[i];
        if (!s.length || (s.address & 3u) || (s.offset & 3u) || (s.length & 3u)) {
            if (error) *error = "unaligned-segment";
            return 0;
        }
        uint32_t done = 0;
        while (done < s.length) {
            if (used >= capacity) {
                if (error) *error = "capacity";
                return 0;
            }
            const uint32_t left = s.length - done;
            out[used].targetAddress = s.address + done;
            out[used].sourceOffset = s.offset + done;
            out[used].length = left < Bmi::kWritePayloadBytes
                                   ? left
                                   : Bmi::kWritePayloadBytes;
            ++used;
            done += out[used - 1].length;
        }
    }
    return used;
}

uint32_t planLzChunks(uint32_t otpBytes, uint32_t *outChunkBytes,
                      uint32_t capacity, const char **error) {
    if (error) *error = "ok";
    if (!otpBytes || !outChunkBytes || !capacity || (otpBytes & 3u)) {
        if (error) *error = "invalid-argument";
        return 0;
    }
    uint32_t used = 0;
    uint32_t done = 0;
    while (done < otpBytes) {
        if (used >= capacity) {
            if (error) *error = "capacity";
            return 0;
        }
        const uint32_t left = otpBytes - done;
        outChunkBytes[used++] = left < Bmi::kLzPayloadBytes
                                    ? left
                                    : Bmi::kLzPayloadBytes;
        done += outChunkBytes[used - 1];
    }
    return used;
}

} // namespace Ath10kCore
