#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 把 itlwm 的 IO80211 私有头文件同步到 build/io80211-include/。
# 这些头文件不提交到本仓库；发布构建必须按目标 macOS SDK 重新核对。
#
# 用法：
#   sh scripts/sync-io80211-headers.sh [source-dir] [dest-dir]

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
SRC=${1:-"$PROJ_ROOT/../itlwm/include/Airport"}
DST=${2:-"$PROJ_ROOT/build/io80211-include/Airport"}

if [ ! -d "$SRC" ]; then
    echo "ERROR: source not found: $SRC" >&2
    exit 1
fi
if [ ! -f "$SRC/IO80211Controller.h" ]; then
    echo "ERROR: source does not look like itlwm/include/Airport" >&2
    exit 1
fi

mkdir -p "$(dirname "$DST")"
# 不删除目标目录中的旧文件，避免破坏并发构建；构建前可手动清理。
cp -R "$SRC/." "$DST/"

echo "Synced IO80211 headers:"
echo "  from $SRC"
echo "  to   $DST"
shasum -a 256 "$SRC/IO80211Controller.h" "$SRC/IO80211InfraProtocol.h" 2>/dev/null || true