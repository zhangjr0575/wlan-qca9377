// WPA2-PSK 的 PMK 推导（PBKDF2-HMAC-SHA1，IEEE 802.11i H.4）
//
// 为什么要自带实现：itl80211/openbsd/crypto/sha1-pbkdf2.c 里的 pbkdf2_sha1()
// 没有被编进 AirportItlwm-Sequoia target（真机 M1d87 构建后 nm -u 出现
// `_pbkdf2_sha1` 未定义符号，kext 会加载失败）。这里用纯逻辑重写一遍，
// 好处是可以放进 tests/ 离线自测（IEEE 802.11i 的标准测试向量）。
//
// 只用于**联调自测连接**：把 boot-arg 里的口令推导成 PMK；正常运行路径由
// macOS 通过 net80211 ioctl 下发 PMK，不需要这里。
#pragma once

#include <IOKit/IOTypes.h>

namespace Ath10k {

// ------------------------------------------------------------------ SHA-1
struct Sha1Ctx {
    UInt32 state[5];
    UInt64 bytes;
    UInt8  block[64];
    UInt32 used;
};

inline void sha1Init(Sha1Ctx &c)
{
    c.state[0] = 0x67452301u; c.state[1] = 0xefcdab89u;
    c.state[2] = 0x98badcfeu; c.state[3] = 0x10325476u;
    c.state[4] = 0xc3d2e1f0u;
    c.bytes = 0; c.used = 0;
}

inline UInt32 sha1Rol(UInt32 v, UInt32 n) { return (v << n) | (v >> (32 - n)); }

inline void sha1Transform(UInt32 state[5], const UInt8 block[64])
{
    UInt32 w[80];
    for (UInt32 i = 0; i < 16; ++i)
        w[i] = (UInt32(block[4 * i]) << 24) | (UInt32(block[4 * i + 1]) << 16) |
               (UInt32(block[4 * i + 2]) << 8) | UInt32(block[4 * i + 3]);
    for (UInt32 i = 16; i < 80; ++i)
        w[i] = sha1Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    UInt32 a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (UInt32 i = 0; i < 80; ++i) {
        UInt32 f, k;
        if (i < 20)      { f = (b & c) | (~b & d);            k = 0x5a827999u; }
        else if (i < 40) { f = b ^ c ^ d;                     k = 0x6ed9eba1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);   k = 0x8f1bbcdcu; }
        else             { f = b ^ c ^ d;                     k = 0xca62c1d6u; }
        const UInt32 t = sha1Rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = sha1Rol(b, 30); b = a; a = t;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

inline void sha1Update(Sha1Ctx &c, const UInt8 *data, UInt32 len)
{
    c.bytes += len;
    for (UInt32 i = 0; i < len; ++i) {
        c.block[c.used++] = data[i];
        if (c.used == 64) {
            sha1Transform(c.state, c.block);
            c.used = 0;
        }
    }
}

inline void sha1Final(Sha1Ctx &c, UInt8 digest[20])
{
    const UInt64 bits = c.bytes * 8u;
    UInt8 pad = 0x80;
    sha1Update(c, &pad, 1);
    UInt8 zero = 0;
    while (c.used != 56)
        sha1Update(c, &zero, 1);
    UInt8 lenBytes[8];
    for (UInt32 i = 0; i < 8; ++i)
        lenBytes[i] = static_cast<UInt8>((bits >> (56 - 8 * i)) & 0xffu);
    // 直接写入 block，避免把长度也算进 bytes
    for (UInt32 i = 0; i < 8; ++i)
        c.block[56 + i] = lenBytes[i];
    sha1Transform(c.state, c.block);
    for (UInt32 i = 0; i < 5; ++i) {
        digest[4 * i]     = static_cast<UInt8>((c.state[i] >> 24) & 0xffu);
        digest[4 * i + 1] = static_cast<UInt8>((c.state[i] >> 16) & 0xffu);
        digest[4 * i + 2] = static_cast<UInt8>((c.state[i] >> 8) & 0xffu);
        digest[4 * i + 3] = static_cast<UInt8>(c.state[i] & 0xffu);
    }
}

inline void sha1(const UInt8 *data, UInt32 len, UInt8 out[20])
{
    Sha1Ctx c;
    sha1Init(c);
    sha1Update(c, data, len);
    sha1Final(c, out);
}

// ------------------------------------------------------------------ HMAC-SHA1
inline void hmacSha1(const UInt8 *key, UInt32 keyLen,
                     const UInt8 *data, UInt32 dataLen, UInt8 out[20])
{
    UInt8 k[64];
    for (UInt32 i = 0; i < 64; ++i) k[i] = 0;
    if (keyLen > 64) {
        sha1(key, keyLen, k);          // 只用前 20 字节，其余保持 0
    } else {
        for (UInt32 i = 0; i < keyLen; ++i) k[i] = key[i];
    }
    UInt8 ipad[64], opad[64];
    for (UInt32 i = 0; i < 64; ++i) {
        ipad[i] = static_cast<UInt8>(k[i] ^ 0x36);
        opad[i] = static_cast<UInt8>(k[i] ^ 0x5c);
    }
    UInt8 inner[20];
    {
        Sha1Ctx c;
        sha1Init(c);
        sha1Update(c, ipad, 64);
        sha1Update(c, data, dataLen);
        sha1Final(c, inner);
    }
    Sha1Ctx c;
    sha1Init(c);
    sha1Update(c, opad, 64);
    sha1Update(c, inner, 20);
    sha1Final(c, out);
}

// ------------------------------------------------------------------ PBKDF2
// 返回 false 表示参数非法（口令长度必须在 8..63）。
inline bool deriveWpaPmk(const char *passphrase, const UInt8 *ssid, UInt32 ssidLen,
                         UInt8 pmk[32], UInt32 iterations = 4096)
{
    if (!passphrase || !ssid || ssidLen == 0 || ssidLen > 32 || !pmk)
        return false;
    UInt32 passLen = 0;
    while (passphrase[passLen]) ++passLen;
    if (passLen < 8 || passLen > 63)
        return false;

    // 第一个（也是唯一需要的）PBKDF2 块：F(P, S, c, 1)
    UInt8 salt[32 + 4];
    for (UInt32 i = 0; i < ssidLen; ++i) salt[i] = ssid[i];
    salt[ssidLen]     = 0;
    salt[ssidLen + 1] = 0;
    salt[ssidLen + 2] = 0;
    salt[ssidLen + 3] = 1;

    UInt8 u[20], acc[20];
    hmacSha1(reinterpret_cast<const UInt8 *>(passphrase), passLen,
             salt, ssidLen + 4, u);
    for (UInt32 i = 0; i < 20; ++i) acc[i] = u[i];
    for (UInt32 iter = 1; iter < iterations; ++iter) {
        hmacSha1(reinterpret_cast<const UInt8 *>(passphrase), passLen, u, 20, u);
        for (UInt32 i = 0; i < 20; ++i) acc[i] ^= u[i];
    }
    for (UInt32 i = 0; i < 20; ++i) pmk[i] = acc[i];

    // 第二个块的前 12 字节，凑够 32 字节 PMK
    salt[ssidLen + 3] = 2;
    hmacSha1(reinterpret_cast<const UInt8 *>(passphrase), passLen,
             salt, ssidLen + 4, u);
    for (UInt32 i = 0; i < 20; ++i) acc[i] = u[i];
    for (UInt32 iter = 1; iter < iterations; ++iter) {
        hmacSha1(reinterpret_cast<const UInt8 *>(passphrase), passLen, u, 20, u);
        for (UInt32 i = 0; i < 20; ++i) acc[i] ^= u[i];
    }
    for (UInt32 i = 0; i < 12; ++i) pmk[20 + i] = acc[i];
    return true;
}

} // namespace Ath10k
