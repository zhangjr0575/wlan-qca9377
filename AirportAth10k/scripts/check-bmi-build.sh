#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译检查：启用 ATH10K_BOOTPROBE_BMI=1 时 Ath10kPciDevice.cpp 仍可编译。
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
MKSDK=${MKSDK:-"$PROJ_ROOT/../Ath10kMac/MacKernelSDK"}
SDK=$(xcrun --show-sdk-path)

xcrun clang++ -std=c++17 -mkernel -fapple-kext -fno-exceptions -fno-rtti \
    -Wno-invalid-offsetof -Wno-inconsistent-missing-override -Wno-vla-cxx-extension \
    -DKERNEL -DATH10K_BOOTPROBE_BMI=1 \
    -I"$PROJ_ROOT/src/common" -I"$PROJ_ROOT/src/core" -I"$PROJ_ROOT/src/hal" \
    -I"$PROJ_ROOT/src/firmware" -I"$PROJ_ROOT/src/kext" -I"$PROJ_ROOT/src/m3" \
    -I"$PROJ_ROOT/src/m3/port/include" -I"$PROJ_ROOT/src/m3/port/shared" \
    -I"$MKSDK/Headers" -I"$SDK/System/Library/Frameworks/Kernel.framework/Headers" \
    -fsyntax-only "$PROJ_ROOT/src/hal/Ath10kPciDevice.cpp"

echo "BMI-enabled bootprobe compile check passed"
