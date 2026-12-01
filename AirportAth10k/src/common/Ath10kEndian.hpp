// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 小端读写。内核/宿主通用，不依赖 IOKit。

#pragma once

#include <stdint.h>
#include <stddef.h>

namespace Ath10kCore {

inline void writeLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}
inline void writeLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}
inline uint16_t readLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}
inline uint32_t readLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t readLe64(const uint8_t *p) {
    return static_cast<uint64_t>(readLe32(p)) |
           (static_cast<uint64_t>(readLe32(p + 4)) << 32);
}
inline void writeLe64(uint8_t *p, uint64_t v) {
    writeLe32(p, static_cast<uint32_t>(v & 0xffffffffu));
    writeLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

} // namespace Ath10kCore
