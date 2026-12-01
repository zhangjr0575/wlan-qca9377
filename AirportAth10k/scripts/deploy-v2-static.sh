#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 静态 attach 测试：把 V2 骨架以 Ath10kBootProbe.kext 的路径部署到 EFI，
# 便于复用现有免密部署入口。V2 bundle 内部仍使用 AirportAth10kV2 可执行文件。
set -eu

cd "$(dirname "$0")/.."
SRC=build/AirportAth10kV2.kext
WRAPPER=/Library/PrivilegedHelperTools/airportath10k-deploy

[ -d "$SRC" ] || {
    echo "ERROR: 缺少 ${SRC}，先运行 make v2" >&2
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
STAGE="build/stage-v2-$STAMP"
mkdir -p "$STAGE"
ditto "$SRC" "$STAGE/Ath10kBootProbe.kext"
ln -sfn "stage-v2-$STAMP" build/stage-latest
exec sudo -n "$WRAPPER"
