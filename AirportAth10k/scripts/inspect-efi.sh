#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 只读检查所有 EFI 分区：挂载、列目录、查找 OpenCore config（需 sudo）。
set -eu
STAMP=$(date +%Y%m%d-%H%M%S)
OUT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)/build/efi-inspect/$STAMP"
[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo sh $0"; exit 1; }
mkdir -p "$OUT"

diskutil list > "$OUT/diskutil-list.txt" 2>&1 || true
for id in $(diskutil list 2>/dev/null | awk '/EFI/ { for (i=1;i<=NF;i++) if ($i ~ /^disk[0-9]+s[0-9]+$/) print $i }' | sort -u); do
  echo "===== $id =====" | tee -a "$OUT/summary.txt"
  diskutil info "$id" > "$OUT/$id-info.txt" 2>&1 || true
  grep -E 'Volume Name|Mounted|Mount Point|Disk Size|Internal|Content' "$OUT/$id-info.txt" | tee -a "$OUT/summary.txt" || true
  mp="/Volumes/EFIInspect-$id-$$"
  mkdir -p "$mp"
  if ! diskutil mount -mountPoint "$mp" "$id" >/dev/null 2>&1; then
    if ! diskutil mount "$id" >/dev/null 2>&1; then
      echo "  MOUNT FAILED" | tee -a "$OUT/summary.txt"
      rmdir "$mp" 2>/dev/null || true
      continue
    fi
    mp=$(diskutil info -plist "$id" 2>/dev/null | plutil -extract MountPoint raw -o - - 2>/dev/null || true)
  fi
  echo "  mount=$mp" | tee -a "$OUT/summary.txt"
  ls -la "$mp" > "$OUT/$id-root.txt" 2>&1 || true
  ls -la "$mp/EFI" > "$OUT/$id-EFI.txt" 2>&1 || true
  ls -la "$mp/EFI/OC" > "$OUT/$id-OC.txt" 2>&1 || true
  find "$mp/EFI" -maxdepth 3 -type f > "$OUT/$id-files.txt" 2>/dev/null || true
  if [ -f "$mp/EFI/OC/config.plist" ]; then
    cp -p "$mp/EFI/OC/config.plist" "$OUT/$id-config.plist" 2>/dev/null || true
    echo "  FOUND OpenCore config" | tee -a "$OUT/summary.txt"
    plutil -p "$mp/EFI/OC/config.plist" 2>/dev/null | grep -A8 '"Debug"' > "$OUT/$id-debug.txt" || true
  else
    echo "  no EFI/OC/config.plist" | tee -a "$OUT/summary.txt"
  fi
  diskutil unmount "$id" >/dev/null 2>&1 || true
  rmdir "$mp" 2>/dev/null || true
done
echo "结果目录：$OUT"
cat "$OUT/summary.txt"
