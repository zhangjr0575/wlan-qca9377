#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 扫描所有 EFI 分区，找到 OpenCore config.plist 并打开调试日志（需 sudo）。
set -eu
PB=/usr/libexec/PlistBuddy
STAMP=$(date +%Y%m%d-%H%M%S)
[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo sh $0"; exit 1; }

find_config() {
  for id in $(diskutil list 2>/dev/null | awk '/EFI/ { for (i=1;i<=NF;i++) if ($i ~ /^disk[0-9]+s[0-9]+$/) print $i }' | sort -u); do
    mp="/Volumes/OCDebug-$id-$$"
    mkdir -p "$mp"
    if ! diskutil mount -mountPoint "$mp" "$id" >/dev/null 2>&1; then
      if ! diskutil mount "$id" >/dev/null 2>&1; then
        rmdir "$mp" 2>/dev/null || true
        continue
      fi
      mp=$(diskutil info -plist "$id" 2>/dev/null | plutil -extract MountPoint raw -o - - 2>/dev/null || true)
    fi
    if [ -n "$mp" ] && [ -f "$mp/EFI/OC/config.plist" ]; then
      FOUND_DISK=$id
      FOUND_MNT=$mp
      return 0
    fi
    diskutil unmount "$id" >/dev/null 2>&1 || true
    rmdir "$mp" 2>/dev/null || true
  done
  return 1
}

FOUND_DISK=""; FOUND_MNT=""
if ! find_config; then
  echo "未找到包含 EFI/OC/config.plist 的 EFI 分区。请确认 OpenCore EFI 已插好/挂载。" >&2
  exit 1
fi
CONFIG="$FOUND_MNT/EFI/OC/config.plist"
cp -p "$CONFIG" "$CONFIG.bak-$STAMP"

set_bool() { $PB -c "Set :$1 $2" "$CONFIG" 2>/dev/null || $PB -c "Add :$1 bool $2" "$CONFIG"; }
set_int()  { $PB -c "Set :$1 $2" "$CONFIG" 2>/dev/null || $PB -c "Add :$1 integer $2" "$CONFIG"; }
set_str()  { $PB -c "Set :$1 $2" "$CONFIG" 2>/dev/null || $PB -c "Add :$1 string $2" "$CONFIG"; }

set_bool Misc:Debug:AppleDebug true
set_bool Misc:Debug:ApplePanic true
set_int  Misc:Debug:Target 67
set_int  Misc:Debug:DisplayLevel 2147483650
$PB -c 'Delete :Misc:Debug:LogModules' "$CONFIG" 2>/dev/null || true
set_bool Misc:Boot:Verbose true

BOOTARGS_KEY='7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args'
CUR=$($PB -c "Print :NVRAM:Add:$BOOTARGS_KEY" "$CONFIG" 2>/dev/null || true)
case "$CUR" in
  *keepsyms=1*) ;;
  *) set_str "NVRAM:Add:$BOOTARGS_KEY" "${CUR:+$CUR }-v keepsyms=1 debug=0x100" ;;
esac

plutil -lint "$CONFIG" >/dev/null
echo "找到 OpenCore EFI：$FOUND_DISK -> $FOUND_MNT"
echo "已备份：$CONFIG.bak-$STAMP"
echo "已开启 OpenCore Debug。重启后若卡死，用备份 EFI 进入并运行："
echo "  sudo sh scripts/collect-opencore-all.sh"
diskutil unmount "$FOUND_DISK" >/dev/null 2>&1 || true
