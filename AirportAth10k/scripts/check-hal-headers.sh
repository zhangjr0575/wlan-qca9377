#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译期检查 HAL/固件/安全头文件在内核环境下可用。
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
MKSDK=${MKSDK:-"$PROJ_ROOT/../Ath10kMac/MacKernelSDK"}
SDK=$(xcrun --show-sdk-path)
OUT="$PROJ_ROOT/build/hal-headers-check.cpp"

mkdir -p "$PROJ_ROOT/build"
cat > "$OUT" <<'CPP'
#include <sys/types.h>
#include "Ath10kTypes.hpp"
#include "Ath10kRegisters.hpp"
#include "Ath10kBmiCodec.hpp"
#include "Ath10kCeRing.hpp"
#include "Ath10kDma.hpp"
#include "Ath10kBootSequencer.hpp"
#include "Ath10kFirmware.hpp"
#include "Ath10kKernelCrypto.hpp"
#include "Ath10kSecurity.hpp"
#include "Ath10kSupplicant.hpp"

static Ath10kCore::DmaBuffer gDma;
static Ath10kCore::Reg::CeDescriptor gSrc[16];
static Ath10kCore::Reg::CeDescriptor gDst[16];
static Ath10kCore::SourceRing gSource;
static Ath10kCore::DestinationRing gDest;
using Supplicant = AthSecurity::Supplicant<Ath10kCore::KernelCrypto>;
static Supplicant gSupplicant;

int airportath10k_hal_headers_check() {
    return gDma.allocated() || gSource.init(gSrc, 16) || gDest.init(gDst, 16) ||
           gSupplicant.outputLength;
}
CPP

xcrun clang++ -std=c++17 -mkernel -fapple-kext -fno-exceptions -fno-rtti \
    -Wno-invalid-offsetof -Wno-inconsistent-missing-override -Wno-vla-cxx-extension \
    -DKERNEL \
    -I"$PROJ_ROOT/src/common" -I"$PROJ_ROOT/src/core" -I"$PROJ_ROOT/src/hal" \
    -I"$PROJ_ROOT/src/firmware" \
    -I"$MKSDK/Headers" -I"$SDK/System/Library/Frameworks/Kernel.framework/Headers" \
    -fsyntax-only "$OUT"

echo "HAL header compile check passed"
echo "  $OUT"
