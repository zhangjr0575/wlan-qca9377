#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译期检查 IO80211 / apple80211 关键结构体 ABI。
# 用法：
#   sh scripts/check-io80211-abi.sh [__MAC_14_0|__MAC_15_2]

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
TARGET=${1:-__MAC_14_0}
INCLUDE=${IO80211_INCLUDE:-"$PROJ_ROOT/../itlwm/include"}
MKSDK=${MKSDK:-"$PROJ_ROOT/../Ath10kMac/MacKernelSDK"}
SDK=$(xcrun --show-sdk-path)
OUT="$PROJ_ROOT/build/abi-check.cpp"

mkdir -p "$PROJ_ROOT/build"

if [ ! -f "$INCLUDE/Airport/apple80211_ioctl.h" ]; then
    echo "ERROR: IO80211 headers not found at $INCLUDE" >&2
    exit 1
fi

cat > "$OUT" <<EOF
#include <sys/types.h>
#include <Airport/Apple80211.h>
#include <Airport/apple80211_ioctl.h>
#include <Airport/apple80211_var.h>
#include <stddef.h>

static_assert(sizeof(apple80211_channel) == 12, "apple80211_channel ABI");
static_assert(sizeof(apple80211_key) == 0x94, "apple80211_key ABI");
static_assert(offsetof(apple80211_key, key_ea) == 92, "key_ea offset");
static_assert(offsetof(apple80211_key, key_rsc_len) == 80, "key_rsc_len offset");
#if __IO80211_TARGET == __MAC_15_2
static_assert(sizeof(apple80211_capability_data) == 0x18, "Sequoia capability ABI");
#elif __IO80211_TARGET >= __MAC_14_0
static_assert(sizeof(apple80211_capability_data) == 20, "Sonoma capability ABI");
#endif
int airportath10k_abi_check = 0;
EOF

EXTRA=
case "$TARGET" in
    __MAC_15_2|__MAC_15_*) EXTRA="-DAIRPORT_WCL -DIO80211FAMILY_V2" ;;
esac

xcrun clang++ -std=c++17 -mkernel -fapple-kext -fno-exceptions -fno-rtti -Wno-invalid-offsetof -Wno-inconsistent-missing-override -Wno-vla-cxx-extension \
    -DKERNEL -D__IO80211_TARGET="$TARGET" $EXTRA \
    -I"$INCLUDE" -I"$MKSDK/Headers" \
    -I"$SDK/System/Library/Frameworks/Kernel.framework/Headers" \
    -fsyntax-only "$OUT"

echo "ABI check passed for $TARGET"
echo "  headers: $INCLUDE"