// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct Ath10kConnectRequest {
    char ssid[33];
    char password[65];
    uint8_t reserved[2];
} Ath10kConnectRequest;
#ifdef __cplusplus
}
static_assert(sizeof(Ath10kConnectRequest) == 100, "connect request ABI");
#endif
