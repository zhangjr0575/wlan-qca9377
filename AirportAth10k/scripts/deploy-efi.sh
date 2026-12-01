#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 将 AirportAth10k 的 kext 部署到 OpenCore EFI。
#
# 安全策略：
#   - 默认只接受外置 EFI；内置 EFI 必须显式 --allow-internal。
#   - 挂载后必须验证 EFI/OC/OpenCore.efi、config.plist、Kexts 和 Kernel.Add。
#   - 覆盖前备份旧 config.plist 和同名 kext。
#   - 默认不改 config.plist；加 --add-config 才会更新 Kernel -> Add。
#
# 用法：
#   sudo sh scripts/deploy-efi.sh --disk disk2s1 build/Ath10kProbe.kext
#   sudo sh scripts/deploy-efi.sh --mount /Volumes/EFI build/Ath10kBootProbe.kext --allow-internal
#   sudo sh scripts/deploy-efi.sh --disk disk2s1 build/Ath10kProbe.kext --add-config --yes
#   sudo sh scripts/deploy-efi.sh --disk disk2s1 build/Ath10kProbe.kext --add-config --sip-off --yes
#
# 部署完成后不自动重启；由使用者手动重启。
#
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROJ_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
PB=/usr/libexec/PlistBuddy

KEXT=""
DISK=""
MOUNT_ARG=""
ALLOW_INTERNAL=0
ADD_CONFIG=0
SIP_OFF=0
DISABLE_CONFLICTS=0
ALLOW_CONFLICTS=0
DRY_RUN=0
ASSUME_YES=0
KEEP_MOUNTED=0
MOUNTED_BY_US=0
DISK_MOUNT=""

usage() {
    cat <<'USAGE'
用法: sudo sh scripts/deploy-efi.sh [选项] [kext]

选项:
  --disk diskXsY        目标 EFI 分区（如 disk2s1）；不指定时自动查找唯一外置 EFI
  --mount PATH          使用已挂载的 EFI 路径（与 --disk 二选一）
  --allow-internal      允许写入内置 EFI（默认拒绝）
  --add-config          更新 EFI/OC/config.plist 的 Kernel -> Add
  --sip-off             将 csr-active-config 设为 FF0F0000（彻底关闭 SIP）
  --disable-conflicts   禁用已知冲突的 Kernel -> Add 条目
  --allow-conflicts     有冲突仍继续（不推荐）
  --dry-run             只校验并打印计划，不写文件
  --keep-mounted        结束后不卸载由脚本挂载的 EFI
  --yes                 跳过确认
  -h, --help            显示帮助

默认 kext: build/Ath10kProbe.kext
USAGE
}

fail() { echo "ERROR: $*" >&2; exit 1; }
warn() { echo "WARNING: $*" >&2; }

cleanup() {
    if [ "$MOUNTED_BY_US" -eq 1 ] && [ "$KEEP_MOUNTED" -eq 0 ] && [ -n "$DISK" ]; then
        diskutil unmount "$DISK" >/dev/null 2>&1 || \
            warn "无法自动卸载 ${DISK}，请手动 diskutil unmount $DISK"
    fi
}
trap cleanup EXIT INT TERM

info_raw() {
    # info_raw <disk-or-mount> <plist-key>
    diskutil info -plist "$1" 2>/dev/null | \
        plutil -extract "$2" raw -o - - 2>/dev/null || true
}

while [ $# -gt 0 ]; do
    case "$1" in
        --disk)
            [ $# -ge 2 ] || fail "--disk 需要 diskXsY 参数"
            DISK=$2; shift 2 ;;
        --mount)
            [ $# -ge 2 ] || fail "--mount 需要路径参数"
            MOUNT_ARG=$2; shift 2 ;;
        --allow-internal) ALLOW_INTERNAL=1; shift ;;
        --add-config) ADD_CONFIG=1; shift ;;
        --sip-off) SIP_OFF=1; ADD_CONFIG=1; shift ;;
        --disable-conflicts) DISABLE_CONFLICTS=1; shift ;;
        --allow-conflicts) ALLOW_CONFLICTS=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --keep-mounted) KEEP_MOUNTED=1; shift ;;
        --yes) ASSUME_YES=1; shift ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        -*) fail "未知选项：$1（--help 查看用法）" ;;
        *) KEXT=$1; shift ;;
    esac
done
[ $# -eq 0 ] || [ -n "$KEXT" ] || KEXT=$1

if [ "$(id -u)" -ne 0 ] && [ "$DRY_RUN" -ne 1 ]; then
    fail "需要 root：请使用 sudo sh scripts/deploy-efi.sh ...（--dry-run 可免 root 校验已挂载 EFI）"
fi
command -v diskutil >/dev/null 2>&1 || fail "缺少 diskutil"
[ -x "$PB" ] || fail "缺少 $PB"

[ -n "$KEXT" ] || KEXT="$PROJ_ROOT/build/Ath10kProbe.kext"
[ -e "$KEXT" ] || fail "kext 不存在：${KEXT}（先 make probe / make bootprobe）"
KEXT=$(CDPATH= cd -- "$(dirname -- "$KEXT")" && pwd)/$(basename -- "$KEXT")
[ -d "$KEXT" ] || fail "不是 kext bundle：$KEXT"
[ -f "$KEXT/Contents/Info.plist" ] || fail "缺少 Contents/Info.plist：$KEXT"

BUNDLE_NAME=$(basename -- "$KEXT")
BUNDLE_ID=$($PB -c 'Print :CFBundleIdentifier' "$KEXT/Contents/Info.plist" 2>/dev/null) || \
    fail "无法读取 CFBundleIdentifier"
EXECUTABLE=$($PB -c 'Print :CFBundleExecutable' "$KEXT/Contents/Info.plist" 2>/dev/null) || \
    fail "无法读取 CFBundleExecutable"
case "$BUNDLE_ID" in
    io.github.airportath10k.*) ;;
    *) fail "拒绝部署非本项目 bundle：$BUNDLE_ID" ;;
esac
[ -f "$KEXT/Contents/MacOS/$EXECUTABLE" ] || fail "缺少可执行文件：$EXECUTABLE"
file "$KEXT/Contents/MacOS/$EXECUTABLE" | grep -q 'Mach-O 64-bit' || \
    fail "可执行文件不是 64 位 Mach-O：$EXECUTABLE"
if command -v lipo >/dev/null 2>&1; then
    lipo -archs "$KEXT/Contents/MacOS/$EXECUTABLE" | grep -q 'x86_64' || \
        fail "kext 不含 x86_64 架构"
fi
plutil -lint "$KEXT/Contents/Info.plist" >/dev/null || fail "kext Info.plist 校验失败"

# ---- EFI 选择与挂载校验 ----------------------------------------------------

resolve_disk_from_mount() {
    info_raw "$1" DeviceIdentifier
}

mount_target() {
    if [ -n "$MOUNT_ARG" ]; then
        [ -d "$MOUNT_ARG" ] || fail "挂载点不存在：$MOUNT_ARG"
        DISK_MOUNT=$(CDPATH= cd -- "$MOUNT_ARG" && pwd -P) || fail "无法进入 $MOUNT_ARG"
        DISK=$(resolve_disk_from_mount "$DISK_MOUNT")
        [ -n "$DISK" ] || fail "$MOUNT_ARG 不是可识别的磁盘挂载点"
        INFO_CONTENT=$(info_raw "$DISK" Content)
        INFO_FS=$(info_raw "$DISK" FilesystemType)
        INFO_INTERNAL=$(info_raw "$DISK" Internal)
        [ "$INFO_CONTENT" = "EFI" ] || fail "${MOUNT_ARG} 不是 EFI 分区（Content=${INFO_CONTENT}）"
        [ "$INFO_FS" = "msdos" ] || fail "${MOUNT_ARG} 不是 FAT 文件系统（FilesystemType=${INFO_FS}）"
        if [ "$INFO_INTERNAL" = "true" ] && [ "$ALLOW_INTERNAL" -ne 1 ]; then
            fail "$MOUNT_ARG 是内置 EFI。确认要修改内置 EFI 时加 --allow-internal。"
        fi
        return
    fi

    if [ -z "$DISK" ]; then
        echo "未指定 --disk，扫描外置 EFI..."
        CANDIDATES=""
        for id in $(diskutil list 2>/dev/null | awk '
            /^\/dev\/disk/ { next }
            /EFI/ { for (i=1;i<=NF;i++) if ($i ~ /^disk[0-9]+s[0-9]+$/) print $i }
        ' | sort -u); do
            [ "$(info_raw "$id" Content)" = "EFI" ] || continue
            [ "$(info_raw "$id" Internal)" = "false" ] || continue
            CANDIDATES="$CANDIDATES $id"
        done
        # shellcheck disable=SC2086
        set -- $CANDIDATES
        if [ $# -eq 0 ]; then
            fail "未找到外置 EFI。请显式指定 --disk diskXsY，或对内置 EFI 使用 --allow-internal。"
        fi
        if [ $# -gt 1 ]; then
            fail "找到多个外置 EFI：${CANDIDATES}；请用 --disk 指定。"
        fi
        DISK=$1
    fi

    INFO_CONTENT=$(info_raw "$DISK" Content)
    INFO_FS=$(info_raw "$DISK" FilesystemType)
    INFO_INTERNAL=$(info_raw "$DISK" Internal)
    [ "$INFO_CONTENT" = "EFI" ] || fail "${DISK} 不是 EFI 分区（Content=${INFO_CONTENT}）"
    [ "$INFO_FS" = "msdos" ] || fail "${DISK} 不是 FAT 文件系统（FilesystemType=${INFO_FS}）"
    if [ "$INFO_INTERNAL" = "true" ] && [ "$ALLOW_INTERNAL" -ne 1 ]; then
        fail "$DISK 是内置 EFI。确认要修改内置 EFI 时加 --allow-internal。"
    fi

    DISK_MOUNT=$(info_raw "$DISK" MountPoint)
    if [ -z "$DISK_MOUNT" ]; then
        DISK_MOUNT="/Volumes/AirportAth10kEFI-$$"
        mkdir -p "$DISK_MOUNT" || fail "无法创建挂载点 $DISK_MOUNT"
        diskutil mount -mountPoint "$DISK_MOUNT" "$DISK" >/dev/null || \
            fail "挂载 $DISK 失败"
        MOUNTED_BY_US=1
        DISK_MOUNT=$(info_raw "$DISK" MountPoint)
        [ -n "$DISK_MOUNT" ] || fail "挂载后仍无法获取 $DISK 的挂载点"
    fi
}

validate_opencore() {
    OC="$DISK_MOUNT/EFI/OC"
    CONFIG="$OC/config.plist"
    [ -d "$OC" ] || fail "不是 OpenCore EFI：缺少 EFI/OC 目录"
    [ -f "$OC/OpenCore.efi" ] || fail "不是 OpenCore EFI：缺少 EFI/OC/OpenCore.efi"
    [ -f "$CONFIG" ] || fail "不是 OpenCore EFI：缺少 EFI/OC/config.plist"
    [ -d "$OC/Kexts" ] || fail "不是 OpenCore EFI：缺少 EFI/OC/Kexts 目录"
    file "$OC/OpenCore.efi" | grep -q 'PE32+.*EFI application' || \
        fail "EFI/OC/OpenCore.efi 不是 PE32+ EFI 程序"
    plutil -lint "$CONFIG" >/dev/null || fail "OpenCore config.plist 校验失败"
    for key in Kernel Kernel.Add Misc.Boot UEFI; do
        plutil -extract "$key" raw -o /dev/null "$CONFIG" >/dev/null 2>&1 || \
            fail "OpenCore config.plist 缺少 $key"
    done
    if [ "$DRY_RUN" -eq 1 ]; then
        [ -w "$OC/Kexts" ] || warn "EFI/OC/Kexts 当前不可写（dry-run 继续）"
    else
        [ -w "$OC/Kexts" ] || fail "EFI/OC/Kexts 不可写"
    fi
    [ -f "$DISK_MOUNT/EFI/BOOT/BOOTx64.efi" ] || \
        warn "缺少 EFI/BOOT/BOOTx64.efi；确认该 EFI 能从 OpenCore 启动"
    [ -f "$OC/OpenCore.efi" ] || fail "OpenCore.efi 不存在"
}

mount_target
validate_opencore
OC="$DISK_MOUNT/EFI/OC"
CONFIG="$OC/config.plist"
DEST="$OC/Kexts/$BUNDLE_NAME"

FREE_KB=$(df -k "$DISK_MOUNT" 2>/dev/null | awk 'NR==2 {print $4}')
[ -n "$FREE_KB" ] && [ "$FREE_KB" -ge 4096 ] || fail "EFI 剩余空间不足 4 MiB"

# ---- Kernel -> Add 冲突检查 -------------------------------------------------

CONFLICTS=0
find_entry_index() {
    i=0
    while :; do
        bp=$($PB -c "Print :Kernel:Add:$i:BundlePath" "$CONFIG" 2>/dev/null) || break
        if [ "$bp" = "$BUNDLE_NAME" ]; then
            echo "$i"
            return 0
        fi
        i=$((i + 1))
    done
    return 1
}

list_conflicts() {
    CONFLICTS=0
    i=0
    while :; do
        bp=$($PB -c "Print :Kernel:Add:$i:BundlePath" "$CONFIG" 2>/dev/null) || break
        if [ -n "$bp" ] && [ "$bp" != "$BUNDLE_NAME" ]; then
            case "$bp" in
                *AirportItlwm*|*Ath10kMac*|*AirportAth10k*|*Ath10kProbe*|*Ath10kBootProbe*)
                    enabled=$($PB -c "Print :Kernel:Add:$i:Enabled" "$CONFIG" 2>/dev/null || echo unknown)
                    if [ "$enabled" = "true" ]; then
                        echo "  [conflict] $bp (index $i, Enabled=true)"
                        CONFLICTS=$((CONFLICTS + 1))
                    fi
                    ;;
            esac
        fi
        i=$((i + 1))
    done
}

ENTRY_INDEX=$(find_entry_index || true)
if [ "$SIP_OFF" -eq 1 ]; then
    echo "== SIP 配置 =="
    echo "  将写入 NVRAM csr-active-config = FF0F0000（彻底关闭 SIP）"
fi
if [ "$ADD_CONFIG" -eq 1 ]; then
    echo "== Kernel -> Add 冲突检查 =="
    list_conflicts
    if [ "$CONFLICTS" -gt 0 ] && [ "$DISABLE_CONFLICTS" -ne 1 ] && [ "$ALLOW_CONFLICTS" -ne 1 ]; then
        fail "存在 $CONFLICTS 个已启用冲突项；加 --disable-conflicts 或 --allow-conflicts。"
    fi
fi

# ---- 计划与确认 -------------------------------------------------------------

echo
echo "== 部署计划 =="
echo "EFI      : $DISK ($([ "$(info_raw "$DISK" Internal)" = "true" ] && echo internal || echo external))"
echo "挂载点   : $DISK_MOUNT"
echo "OpenCore : $OC/OpenCore.efi"
echo "kext     : $KEXT"
echo "目标     : $DEST"
if [ "$ADD_CONFIG" -eq 1 ]; then
    if [ -n "${ENTRY_INDEX:-}" ]; then
        echo "config   : 更新 Kernel.Add[$ENTRY_INDEX] ($BUNDLE_NAME)"
    else
        echo "config   : 追加 Kernel.Add ($BUNDLE_NAME)"
    fi
else
    echo "config   : 不修改（需要 --add-config）"
fi
[ "$SIP_OFF" -eq 1 ] && echo "SIP      : 关闭（csr-active-config=FF0F0000）"
[ "$CONFLICTS" -gt 0 ] && echo "冲突     : $CONFLICTS 个（--disable-conflicts=${DISABLE_CONFLICTS}）"
echo

if [ "$DRY_RUN" -eq 1 ]; then
    echo "dry-run：未写入任何文件。"
    exit 0
fi

if [ "$ASSUME_YES" -ne 1 ]; then
    printf "继续写入 EFI？[y/N] "
    read -r ANSWER
    case "$ANSWER" in
        y|Y|yes|YES) ;;
        *) echo "已取消。"; exit 1 ;;
    esac
fi

# ---- 备份、复制、配置 -------------------------------------------------------

STAMP=$(date +%Y%m%d-%H%M%S)
# OpenCore/macOS 对未签名 kext 的注入更严格；部署前统一 ad-hoc 签名。
if command -v codesign >/dev/null 2>&1; then
    echo "ad-hoc 签名 kext..."
    codesign --force --deep --sign - --timestamp=none "$KEXT" || \
        warn "ad-hoc 签名失败，继续复制未签名版本"
    chown -R 0:0 "$KEXT" 2>/dev/null || true
fi

BACKUP="$OC/AirportAth10k-Backups/$STAMP"
mkdir -p "$BACKUP" || fail "无法创建备份目录 $BACKUP"
cp -p "$CONFIG" "$BACKUP/config.plist" || fail "备份 config.plist 失败"

if [ -e "$DEST" ]; then
    echo "备份旧 kext: $DEST -> $BACKUP/$BUNDLE_NAME"
    mv "$DEST" "$BACKUP/$BUNDLE_NAME" || fail "移动旧 kext 到备份失败"
fi

restore_kext() {
    if [ -e "$DEST" ]; then
        mv "$DEST" "$BACKUP/failed-$BUNDLE_NAME-$(date +%s)" 2>/dev/null || true
    fi
    if [ -d "$BACKUP/$BUNDLE_NAME" ]; then
        mv "$BACKUP/$BUNDLE_NAME" "$DEST" 2>/dev/null || true
    fi
}

echo "复制 kext..."
if ! ditto --norsrc --noextattr "$KEXT" "$DEST"; then
    restore_kext
    fail "复制 kext 失败，已尝试恢复旧版本"
fi
chmod -R 755 "$DEST" 2>/dev/null || true
chown -R 0:0 "$DEST" 2>/dev/null || true
sync

[ -f "$DEST/Contents/Info.plist" ] || { restore_kext; fail "复制后缺少 Info.plist"; }
[ -x "$DEST/Contents/MacOS/$EXECUTABLE" ] || { restore_kext; fail "复制后缺少可执行文件"; }
cmp -s "$KEXT/Contents/Info.plist" "$DEST/Contents/Info.plist" || {
    restore_kext
    fail "复制后 Info.plist 不一致"
}

configure_sip_off() {
    GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82
    ADD_NODE=":NVRAM:Add:$GUID"
    DEL_NODE=":NVRAM:Delete:$GUID"
    $PB -c 'Print :NVRAM' "$CONFIG" >/dev/null 2>&1 || fail "config.plist 缺少 NVRAM"
    if ! $PB -c 'Print :NVRAM:Add' "$CONFIG" >/dev/null 2>&1; then
        $PB -c 'Add :NVRAM:Add dict' "$CONFIG" >/dev/null
    fi
    if ! $PB -c 'Print :NVRAM:Delete' "$CONFIG" >/dev/null 2>&1; then
        $PB -c 'Add :NVRAM:Delete dict' "$CONFIG" >/dev/null
    fi
    if ! $PB -c "Print $ADD_NODE" "$CONFIG" >/dev/null 2>&1; then
        $PB -c "Add $ADD_NODE dict" "$CONFIG" >/dev/null
    fi
    if ! $PB -c "Print $DEL_NODE" "$CONFIG" >/dev/null 2>&1; then
        $PB -c "Add $DEL_NODE array" "$CONFIG" >/dev/null
    fi

    # 确保 Delete 列表包含 csr-active-config，避免旧值覆盖 Add。
    found=0
    i=0
    while :; do
        value=$($PB -c "Print $DEL_NODE:$i" "$CONFIG" 2>/dev/null) || break
        [ "$value" = "csr-active-config" ] && found=1
        i=$((i + 1))
    done
    if [ "$found" -ne 1 ]; then
        $PB -c "Add $DEL_NODE: string csr-active-config" "$CONFIG" >/dev/null
    fi

    if ! $PB -c "Print $ADD_NODE:csr-active-config" "$CONFIG" >/dev/null 2>&1; then
        $PB -c "Add $ADD_NODE:csr-active-config data" "$CONFIG" >/dev/null
    fi
    # FF0F0000（little-endian 0x0FFF）的 base64 是 /w8AAA==
    plutil -replace "NVRAM.Add.$GUID.csr-active-config" -data "/w8AAA==" "$CONFIG" ||         fail "写入 csr-active-config 失败"
    plutil -lint "$CONFIG" >/dev/null || fail "SIP 配置后 config.plist 校验失败"
    echo "SIP：csr-active-config = FF0F0000（完整关闭）"
}

if [ "$ADD_CONFIG" -eq 1 ]; then
    echo "更新 config.plist..."
    if [ "$DISABLE_CONFLICTS" -eq 1 ] && [ "$CONFLICTS" -gt 0 ]; then
        i=0
        while :; do
            bp=$($PB -c "Print :Kernel:Add:$i:BundlePath" "$CONFIG" 2>/dev/null) || break
            if [ -n "$bp" ] && [ "$bp" != "$BUNDLE_NAME" ]; then
                case "$bp" in
                    *AirportItlwm*|*Ath10kMac*|*AirportAth10k*|*Ath10kProbe*|*Ath10kBootProbe*)
                        $PB -c "Set :Kernel:Add:$i:Enabled false" "$CONFIG" >/dev/null 2>&1 || true
                        ;;
                esac
            fi
            i=$((i + 1))
        done
    fi

    if [ -z "${ENTRY_INDEX:-}" ]; then
        $PB -c 'Add :Kernel:Add: dict' "$CONFIG" >/dev/null || {
            cp -p "$BACKUP/config.plist" "$CONFIG"
            fail "追加 Kernel.Add 条目失败，config 已恢复"
        }
        ENTRY_INDEX=$($PB -c 'Print :Kernel:Add' "$CONFIG" 2>/dev/null | grep -c 'Dict {')
        ENTRY_INDEX=$((ENTRY_INDEX - 1))
    fi

    set_str() {
        key=$1
        value=$2
        if $PB -c "Print :Kernel:Add:$ENTRY_INDEX:$key" "$CONFIG" >/dev/null 2>&1; then
            $PB -c "Set :Kernel:Add:$ENTRY_INDEX:$key $value" "$CONFIG" >/dev/null
        else
            $PB -c "Add :Kernel:Add:$ENTRY_INDEX:$key string $value" "$CONFIG" >/dev/null
        fi
    }
    set_str Arch x86_64
    set_str BundlePath "$BUNDLE_NAME"
    set_str Comment AirportAth10kDeploy
    set_str ExecutablePath "Contents/MacOS/$EXECUTABLE"
    set_str MaxKernel ""
    set_str MinKernel ""
    set_str PlistPath Contents/Info.plist
    if $PB -c "Print :Kernel:Add:$ENTRY_INDEX:Enabled" "$CONFIG" >/dev/null 2>&1; then
        $PB -c "Set :Kernel:Add:$ENTRY_INDEX:Enabled true" "$CONFIG" >/dev/null
    else
        $PB -c "Add :Kernel:Add:$ENTRY_INDEX:Enabled bool true" "$CONFIG" >/dev/null
    fi

    if [ "$SIP_OFF" -eq 1 ]; then
        if ! configure_sip_off; then
            cp -p "$BACKUP/config.plist" "$CONFIG"
            restore_kext
            fail "SIP 配置失败，已恢复 config 和旧 kext"
        fi
    fi

    if ! plutil -lint "$CONFIG" >/dev/null; then
        cp -p "$BACKUP/config.plist" "$CONFIG"
        restore_kext
        fail "config.plist 更新后校验失败，已恢复 config 和旧 kext"
    fi
fi

sync
echo
echo "部署完成。"
echo "备份目录: $BACKUP"
echo "回滚："
echo "  sudo cp '$BACKUP/config.plist' '$CONFIG'"
[ -d "$BACKUP/$BUNDLE_NAME" ] && \
    echo "  sudo mv '$DEST' '$BACKUP/current-$BUNDLE_NAME' && sudo mv '$BACKUP/$BUNDLE_NAME' '$DEST'"
echo
echo "重启前检查："
echo "  sudo plutil -lint '$CONFIG'"
echo "  sudo kmutil showloaded --list-only | grep -i ath10k   # 仅启动后"
echo

