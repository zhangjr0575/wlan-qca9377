#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 受限 root 部署入口。由 /etc/sudoers.d/airportath10k-deploy 授权
# zhangjr 免密执行；只部署 build/stage-latest/Ath10kBootProbe.kext，
# 不接受调用方参数，避免把任意命令提升为 root。
set -eu

PROJ="/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/AirportAth10k"
IMPL="/Library/PrivilegedHelperTools/airportath10k-deploy-impl.sh"
LATEST="$PROJ/build/stage-latest"

[ -d "$LATEST" ] || {
    echo "ERROR: 缺少 ${LATEST}（先运行 scripts/deploy-latest.sh）" >&2
    exit 1
}
STAGE=$(CDPATH= cd -- "$LATEST" && pwd -P)
case "$STAGE" in
    "$PROJ"/build/stage-*) ;;
    *) echo "ERROR: stage-latest 指向不允许的路径：$STAGE" >&2; exit 1 ;;
esac
KEXT="$STAGE/Ath10kBootProbe.kext"
[ -d "$KEXT" ] || {
    echo "ERROR: 缺少 $KEXT" >&2
    exit 1
}

# 磁盘编号会在重启间交换（2026-11-29 已发生两次：disk0/disk1 互换后
# disk0s1 变成 Windows MSR），不能硬编码。唯一可靠判据是"挂载后存在
# EFI/OC/OpenCore.efi + config.plist 的 EFI 分区"。扫描时只读探测，
# 临时挂载后立即卸载，不写任何内容。
find_opencore_disk() {
    found=""
    for id in $(diskutil list 2>/dev/null | awk '
        /^\/dev\/disk/ { next }
        /EFI/ { for (i = 1; i <= NF; i++) if ($i ~ /^disk[0-9]+s[0-9]+$/) print $i }
    ' | sort -u); do
        [ "$(diskutil info -plist "$id" 2>/dev/null |
               plutil -extract Content raw -o - - 2>/dev/null)" = "EFI" ] || continue
        # 已挂载的 EFI：直接检查挂载点
        mp=$(diskutil info -plist "$id" 2>/dev/null |
             plutil -extract MountPoint raw -o - - 2>/dev/null || true)
        if [ -n "$mp" ]; then
            [ -f "$mp/EFI/OC/OpenCore.efi" ] && [ -f "$mp/EFI/OC/config.plist" ] && \
                found="$found $id"
            continue
        fi
        tmp=$(mktemp -d /tmp/ocdetect.XXXXXX) || continue
        if diskutil mount -mountPoint "$tmp" "$id" >/dev/null 2>&1; then
            [ -f "$tmp/EFI/OC/OpenCore.efi" ] && [ -f "$tmp/EFI/OC/config.plist" ] && \
                found="$found $id"
            diskutil unmount "$id" >/dev/null 2>&1 || true
        fi
        rmdir "$tmp" 2>/dev/null || true
    done
    echo "$found"
}

OC_DISKS=$(find_opencore_disk)
[ -n "$OC_DISKS" ] || {
    echo "ERROR: 未找到含 EFI/OC/OpenCore.efi 的 EFI 分区" >&2
    exit 1
}
# shellcheck disable=SC2086
set -- $OC_DISKS
if [ $# -ne 1 ]; then
    echo "ERROR: 找到多个 OpenCore EFI：${OC_DISKS}；无法自动选择，请人工确认后修正本脚本" >&2
    exit 1
fi

exec /bin/sh "$IMPL" \
    --disk "$1" \
    --allow-internal \
    --add-config \
    --disable-conflicts \
    --yes \
    "$KEXT"