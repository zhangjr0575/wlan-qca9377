#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 收集 OpenCore 日志到本项目 build/opencore-logs（需 sudo 运行）。
set -eu
DISK=${1:-disk0s1}
STAMP=$(date +%Y%m%d-%H%M%S)
OUT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)/build/opencore-logs/$STAMP"
MNT="/Volumes/OCLogs-$STAMP"
[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo sh $0 $DISK"; exit 1; }
mkdir -p "$MNT" "$OUT"
diskutil mount -mountPoint "$MNT" "$DISK" >/dev/null
cp -p "$MNT"/EFI/OC/opencore-*.txt "$OUT"/ 2>/dev/null || true
cp -p "$MNT"/EFI/OC/config.plist "$OUT"/ 2>/dev/null || true
diskutil unmount "$DISK" >/dev/null 2>&1 || true
echo "日志已复制到：$OUT"
ls -l "$OUT"
