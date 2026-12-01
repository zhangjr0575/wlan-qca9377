#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译期检查：Ath10kSupplicant<KernelCrypto> 能在内核头文件环境下实例化。
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
MKSDK=${MKSDK:-"$PROJ_ROOT/../Ath10kMac/MacKernelSDK"}
SDK=$(xcrun --show-sdk-path)
OUT="$PROJ_ROOT/build/kernel-crypto-check.cpp"

mkdir -p "$PROJ_ROOT/build"
cat > "$OUT" <<'CPP'
#include "Ath10kTypes.hpp"
#include "Ath10kKernelCrypto.hpp"
#include "Ath10kSecurity.hpp"
#include "Ath10kSupplicant.hpp"

using Supplicant = AthSecurity::Supplicant<Ath10kCore::KernelCrypto>;
static Supplicant gSupplicant;
int airportath10k_kernel_crypto_probe() {
    return gSupplicant.outputLength == 0 ? 0 : 1;
}
CPP

xcrun clang++ -std=c++17 -mkernel -fapple-kext -fno-exceptions -fno-rtti -Wno-invalid-offsetof -Wno-inconsistent-missing-override -Wno-vla-cxx-extension \
    -DKERNEL -I"$PROJ_ROOT/src/common" -I"$PROJ_ROOT/src/core" -I"$PROJ_ROOT/src/hal" \
    -I"$MKSDK/Headers" -I"$SDK/System/Library/Frameworks/Kernel.framework/Headers" \
    -fsyntax-only "$OUT"

echo "Kernel crypto compile check passed"
echo "  $OUT"
