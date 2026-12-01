#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 将当前构建产物放到 build/stage-latest，然后调用已安装的窄范围
# 免密部署入口。不需要 sudo 密码；首次使用前先运行一次
#   sudo sh scripts/install-deploy-sudoers.sh
set -eu

cd "$(dirname "$0")/.."
SRC=build/Ath10kBootProbeFirmware.kext
WRAPPER=/Library/PrivilegedHelperTools/airportath10k-deploy

[ -d "$SRC" ] || {
    echo "ERROR: 缺少 ${SRC}，先运行 make bootprobe-firmware" >&2
    exit 1
}
[ -x "$WRAPPER" ] || {
    echo "ERROR: 未安装 ${WRAPPER}，先运行 sudo sh scripts/install-deploy-sudoers.sh" >&2
    exit 1
}
if [ -e build/stage-latest ] && [ ! -L build/stage-latest ]; then
    echo "ERROR: build/stage-latest 已存在且不是符号链接，请先确认并移走" >&2
    exit 1
fi

STAMP=$(date +%Y%m%d-%H%M%S)
STAGE="build/stage-$STAMP"
mkdir -p "$STAGE"
ditto "$SRC" "$STAGE/Ath10kBootProbe.kext"

# 用相对符号链接切换 stage-latest，避免删除旧目录。
ln -sfn "stage-$STAMP" build/stage-latest

exec sudo -n "$WRAPPER"