#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 部署本项目 refport 副本构建出的 AirportItlwm（参考架构）到 EFI。
# 仅用于验证参考实现基线；bundle 以 Ath10kBootProbe.kext 路径注入。
set -eu

cd "$(dirname "$0")/.."
SRC=refport/itlwm/build-ref/Build/Products/Release/Sequoia/AirportItlwm.kext
WRAPPER=/Library/PrivilegedHelperTools/airportath10k-deploy

[ -d "$SRC" ] || {
    echo "ERROR: 缺少 ${SRC}，先按参考项目方式 xcodebuild" >&2
    exit 1
}
[ -x "$WRAPPER" ] || {
    echo "ERROR: 未安装 $WRAPPER" >&2
    exit 1
}
if [ -e build/stage-latest ] && [ ! -L build/stage-latest ]; then
    echo "ERROR: build/stage-latest 已存在且不是符号链接" >&2
    exit 1
fi

STAMP=$(date +%Y%m%d-%H%M%S)
STAGE="build/stage-ref-$STAMP"
mkdir -p "$STAGE"
ditto "$SRC" "$STAGE/Ath10kBootProbe.kext"
ln -sfn "stage-ref-$STAMP" build/stage-latest
exec sudo -n "$WRAPPER"
