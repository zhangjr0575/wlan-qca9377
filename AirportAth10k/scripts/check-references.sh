#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 可选审计 Ath10kMac/ 与 itlwm/ 参考副本是否匹配快照。
# 此脚本不属于构建/测试流程；参考目录缺失文件不会影响 AirportAth10k 构建。
# 用法：
#   sh scripts/check-references.sh            # 手动审计（非必需）
#   sh scripts/check-references.sh --generate # 重新生成快照（仅在确认参考基线变更时使用）

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE=$(CDPATH= cd -- "$PROJ_ROOT/.." && pwd)
SNAPSHOT="$PROJ_ROOT/docs/reference-snapshot.sha256"
CURRENT="$PROJ_ROOT/build/check-refs.current"

mkdir -p "$PROJ_ROOT/build"

list_files() {
    cd "$WORKSPACE"
    {
        find Ath10kMac \
            \( -path 'Ath10kMac/build' -o -path 'Ath10kMac/MacKernelSDK' \) -prune -o \
            -type f ! -name '.DS_Store' -print
        find itlwm \
            \( -path 'itlwm/build' -o -path 'itlwm/MacKernelSDK' \) -prune -o \
            -type f ! -name '.DS_Store' -print
    } | LC_ALL=C sort
}

generate() {
    cd "$WORKSPACE"
    list_files | while IFS= read -r file; do
        shasum -a 256 "$file"
    done > "$SNAPSHOT"
    echo "Wrote $SNAPSHOT"
}

check() {
    if [ ! -f "$SNAPSHOT" ]; then
        echo "ERROR: optional reference snapshot missing: $SNAPSHOT" >&2
        echo "This does not affect build or tests. Restore the audit baseline only after review." >&2
        exit 1
    fi
    cd "$WORKSPACE"
    list_files | while IFS= read -r file; do
        shasum -a 256 "$file"
    done > "$CURRENT"

    if diff -u "$SNAPSHOT" "$CURRENT" >/dev/null 2>&1; then
        echo "OK: Ath10kMac/ and itlwm/ match the reference snapshot."
        exit 0
    fi

    echo "NOTICE: optional reference audit found differences; build and tests are unaffected:" >&2
    diff -u "$SNAPSHOT" "$CURRENT" | sed -n '1,80p' >&2
    echo "" >&2
    echo "Do not regenerate the snapshot just to silence this notice; review differences only if reference integrity matters." >&2
    exit 0
}

case "${1:-}" in
    --generate) generate ;;
    "") check ;;
    *) echo "usage: $0 [--generate]" >&2; exit 2 ;;
esac