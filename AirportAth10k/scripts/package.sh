#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 打包已构建的 kext。不会签名/公证；发布前请按目标系统完成签名。
# 用法：
#   sh scripts/package.sh [version]

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
VERSION=${1:-0.1.0}
OUT="$PROJ_ROOT/build/package"
STAGE="$OUT/AirportAth10k-$VERSION"

mkdir -p "$STAGE"
if [ -d "$PROJ_ROOT/build/AirportAth10k.kext" ]; then
    cp -R "$PROJ_ROOT/build/AirportAth10k.kext" "$STAGE/"
fi
if [ -d "$PROJ_ROOT/build/Ath10kProbe.kext" ]; then
    cp -R "$PROJ_ROOT/build/Ath10kProbe.kext" "$STAGE/"
fi
cp "$PROJ_ROOT/README.md" "$PROJ_ROOT/LICENSE" "$PROJ_ROOT/NOTICE" "$STAGE/"

(cd "$OUT" && zip -qr "AirportAth10k-$VERSION.zip" "AirportAth10k-$VERSION")
echo "Wrote $OUT/AirportAth10k-$VERSION.zip"
echo "NOTE: kexts are unsigned. Sign/notarize before distribution."
echo "NOTE: firmware is NOT included; see NOTICE for terms."