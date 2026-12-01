// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// Ath10kSupplicant<Crypto> 的内核态 Crypto 后端。
// 使用 xnu 导出的 SHA-1 / AES-128-ECB 与 read_random；
// 不依赖 CommonCrypto（用户态）。

#pragma once

#include <sys/types.h>
#include <sys/random.h>
#include <libkern/crypto/sha1.h>
#include <libkern/crypto/aes.h>

#include "Ath10kTypes.hpp"

namespace Ath10kCore {

struct KernelCrypto {
    static constexpr size_t kSha1Block = 64;
    static constexpr size_t kSha1Digest = 20;

    static bool random(uint8_t *out, size_t length) {
        if (!out || !length) return false;
        read_random(out, static_cast<u_int>(length));
        return true;
    }

    static bool hmac(const uint8_t *key, size_t keyLength,
                     const uint8_t *data, size_t dataLength,
                     uint8_t out[kSha1Digest]) {
        if (!key || !data || !out) return false;

        uint8_t normalized[kSha1Block]{};
        if (keyLength > kSha1Block) {
            SHA1_CTX ctx;
            SHA1Init(&ctx);
            SHA1Update(&ctx, key, keyLength);
            SHA1Final(normalized, &ctx);
        } else {
            copyBytes(normalized, key, keyLength);
        }

        uint8_t ipad[kSha1Block];
        uint8_t opad[kSha1Block];
        for (size_t i = 0; i < kSha1Block; ++i) {
            ipad[i] = static_cast<uint8_t>(normalized[i] ^ 0x36);
            opad[i] = static_cast<uint8_t>(normalized[i] ^ 0x5c);
        }

        uint8_t inner[kSha1Digest];
        SHA1_CTX ctx;
        SHA1Init(&ctx);
        SHA1Update(&ctx, ipad, kSha1Block);
        SHA1Update(&ctx, data, dataLength);
        SHA1Final(inner, &ctx);

        SHA1Init(&ctx);
        SHA1Update(&ctx, opad, kSha1Block);
        SHA1Update(&ctx, inner, kSha1Digest);
        SHA1Final(out, &ctx);

        zeroBytes(normalized, sizeof(normalized));
        zeroBytes(ipad, sizeof(ipad));
        zeroBytes(opad, sizeof(opad));
        zeroBytes(inner, sizeof(inner));
        return true;
    }

    // AES-128-ECB 单块解密，用于 EAPOL Key Descriptor 的 KEK unwrap。
    static bool decrypt(const uint8_t *key, const uint8_t *in, uint8_t out[16]) {
        if (!key || !in || !out) return false;
        aes_decrypt_ctx ctx;
        if (aes_decrypt_key128(key, &ctx) != 0) return false;
        return aes_decrypt(in, out, &ctx) == 0;
    }
};

} // namespace Ath10kCore