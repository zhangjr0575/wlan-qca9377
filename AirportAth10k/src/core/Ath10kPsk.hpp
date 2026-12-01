// SPDX-License-Identifier: GPL-3.0-or-later
// WPA2-PSK 派生：PBKDF2-HMAC-SHA1(passphrase, SSID, 4096, 32)。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "Ath10kTypes.hpp"

namespace AthSecurity {

// Crypto 需提供 hmac(key, keyLen, data, dataLen, out[20])。
template <class Crypto>
inline bool deriveWpaPsk(const char *password, const uint8_t *ssid,
                         size_t ssidLength, uint8_t psk[32]) {
    if (!password || !ssid || !psk || !ssidLength || ssidLength > 32) return false;
    size_t passwordLength = 0;
    while (password[passwordLength]) {
        if (passwordLength >= 63) return false;
        ++passwordLength;
    }
    if (passwordLength < 8) return false;

    uint8_t salt[36];
    Ath10kCore::copyBytes(salt, ssid, ssidLength);
    uint8_t u[20], t[20];
    for (uint32_t block = 1; block <= 2; ++block) {
        salt[ssidLength + 0] = static_cast<uint8_t>(block >> 24);
        salt[ssidLength + 1] = static_cast<uint8_t>(block >> 16);
        salt[ssidLength + 2] = static_cast<uint8_t>(block >> 8);
        salt[ssidLength + 3] = static_cast<uint8_t>(block);
        if (!Crypto::hmac(reinterpret_cast<const uint8_t *>(password), passwordLength,
                          salt, ssidLength + 4, u))
            return false;
        Ath10kCore::copyBytes(t, u, sizeof(t));
        for (uint32_t iteration = 1; iteration < 4096; ++iteration) {
            if (!Crypto::hmac(reinterpret_cast<const uint8_t *>(password), passwordLength,
                              u, sizeof(u), u))
                return false;
            for (uint32_t i = 0; i < sizeof(t); ++i) t[i] ^= u[i];
        }
        const uint32_t offset = (block - 1) * 20;
        const uint32_t bytes = offset + 20 <= 32 ? 20 : 32 - offset;
        Ath10kCore::copyBytes(psk + offset, t, bytes);
    }
    Ath10kCore::zeroBytes(salt, sizeof(salt));
    Ath10kCore::zeroBytes(u, sizeof(u));
    Ath10kCore::zeroBytes(t, sizeof(t));
    return true;
}

} // namespace AthSecurity
