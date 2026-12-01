#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 在当前已启动的 macOS 上加载本项目 kext（需要 root）。
# 默认只加载只读 Ath10kProbe.kext；加载会复位设备的 BootProbe 需要显式 --allow-reset。
#
# 用法：
#   sudo sh scripts/load-kext.sh
#   sudo sh scripts/load-kext.sh build/Ath10kBootProbe.kext --allow-reset
#   sudo sh scripts/load-kext.sh build/Ath10kProbe.kext --reload
#
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
BUNDLE=${1:-"$PROJ_ROOT/build/Ath10kProbe.kext"}
ALLOW_RESET=0
RELOAD=0
for arg in "$@"; do
    [ "$arg" = "--allow-reset" ] && ALLOW_RESET=1
    [ "$arg" = "--reload" ] && RELOAD=1
done

fail() {
    echo "ERROR: $*" >&2
    exit 1
}

[ "$(id -u)" -eq 0 ] || fail "需要 root：请用 sudo sh scripts/load-kext.sh ..."
[ -d "$BUNDLE" ] || fail "kext 不存在：${BUNDLE}（先运行 make probe / make bootprobe）"

BUNDLE_ID=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' \
    "$BUNDLE/Contents/Info.plist" 2>/dev/null) || fail "无法读取 CFBundleIdentifier"
EXECUTABLE=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' \
    "$BUNDLE/Contents/Info.plist" 2>/dev/null) || fail "无法读取 CFBundleExecutable"

case "$BUNDLE" in
    *BootProbe*)
        if [ "$ALLOW_RESET" -ne 1 ]; then
            fail "BootProbe 会复位 Wi-Fi 设备；确认后加 --allow-reset"
        fi
        ;;
esac

echo "== 目标 =="
echo "bundle: $BUNDLE"
echo "id    : $BUNDLE_ID"
echo "exec  : $EXECUTABLE"
echo

echo "== SIP =="
csrutil status 2>/dev/null || true
if ! csrutil status 2>/dev/null | grep -q 'Kext Signing: disabled'; then
    echo "WARNING: Kext Signing 不是 disabled，未签名 kext 可能被拒绝。" >&2
fi

if /usr/bin/kmutil showloaded --list-only 2>/dev/null | grep -q "$BUNDLE_ID"; then
    if [ "$RELOAD" -ne 1 ]; then
        fail "$BUNDLE_ID 已经加载；加 --reload 自动卸载，或先 kmutil unload。"
    fi
    echo "== 卸载已加载的 $BUNDLE_ID =="
    /usr/bin/kmutil unload --bundle-path "$BUNDLE" --no-authorization ||         fail "卸载失败；请先重启"
    sleep 1
fi

if [ -f "$BUNDLE/Contents/MacOS/$EXECUTABLE" ]; then
    echo "== ad-hoc 签名 =="
    /usr/bin/codesign --force --deep --sign - --timestamp=none \
        "$BUNDLE" 2>&1 || echo "WARNING: ad-hoc 签名失败，继续尝试加载" >&2
    # kmutil 在 macOS 15 上要求 kext 文件属主 root:wheel。
    chown -R 0:0 "$BUNDLE" 2>/dev/null || true
    chmod -R 755 "$BUNDLE" 2>/dev/null || true
fi

echo "== 加载 =="
if ! /usr/bin/kmutil load --bundle-path "$BUNDLE" --no-authorization -v; then
    echo "kmutil load 失败，尝试 kextutil -load 回退..." >&2
    /usr/bin/kextutil -load "$BUNDLE" || {
        echo "== 诊断 ==" >&2
        /usr/bin/kmutil print-diagnostics --bundle-path "$BUNDLE" 2>&1 | tail -40 >&2
        fail "加载失败"
    }
fi

sleep 2
echo
echo "== 已加载 =="
/usr/bin/kmutil showloaded --list-only 2>/dev/null | grep "$BUNDLE_ID" || true

STAMP=$(date +%Y%m%d-%H%M%S)
IOREG_OUT="$PROJ_ROOT/build/ioreg-$STAMP.txt"
LOG_OUT="$PROJ_ROOT/build/log-$STAMP.txt"
/usr/sbin/ioreg -r -l -c "Ath10kPciProbe" > "$IOREG_OUT" 2>/dev/null || true
/usr/sbin/ioreg -r -l -c "Ath10kPciDevice" >> "$IOREG_OUT" 2>/dev/null || true
/usr/bin/log show --last 3m --style compact \
    --predicate 'process == "kernel" AND (eventMessage CONTAINS "Ath10kProbe" OR eventMessage CONTAINS "Ath10kPciDevice")' \
    > "$LOG_OUT" 2>/dev/null || true

echo "ioreg: $IOREG_OUT"
echo "log  : $LOG_OUT"
echo
echo "== 关键属性 =="
grep -E 'Ath10kProbe|Ath10kBootProbe|Ath10kPciDevice' "$IOREG_OUT" | head -40 || true
echo
echo "卸载：sudo kmutil unload --bundle-path '$BUNDLE' --no-authorization"
