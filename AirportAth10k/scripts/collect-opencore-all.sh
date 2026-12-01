#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 扫描 EFI 分区并收集 OpenCore 日志/配置（需 sudo）。
set -eu
STAMP=$(date +%Y%m%d-%H%M%S)
OUT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)/build/opencore-logs/$STAMP-all"
mkdir -p "$OUT"
[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo sh $0"; exit 1; }
: > "$OUT/files.txt"

for id in $(diskutil list 2>/dev/null | awk '/EFI/ { for (i=1;i<=NF;i++) if ($i ~ /^disk[0-9]+s[0-9]+$/) print $i }' | sort -u); do
  mp="/Volumes/OCLogs-$id-$$"
  mkdir -p "$mp"
  if ! diskutil mount -mountPoint "$mp" "$id" >/dev/null 2>&1; then
    if ! diskutil mount "$id" >/dev/null 2>&1; then
      rmdir "$mp" 2>/dev/null || true
      continue
    fi
    mp=$(diskutil info -plist "$id" 2>/dev/null | plutil -extract MountPoint raw -o - - 2>/dev/null || true)
  fi
  [ -n "$mp" ] || { diskutil unmount "$id" >/dev/null 2>&1 || true; continue; }
  echo "== $id -> $mp ==" >> "$OUT/files.txt"
  find "$mp" -maxdepth 4 -type f \( -iname '*opencore*' -o -iname '*.log' -o -iname '*.txt' \) -print >> "$OUT/files.txt" 2>/dev/null || true
  LIST="$OUT/$id-files.txt"
  find "$mp" -maxdepth 4 -type f \( -iname '*opencore*' -o -iname '*.log' -o -iname '*.txt' \) -print > "$LIST" 2>/dev/null || true
  while IFS= read -r f; do
    rel=${f#"$mp"/}
    mkdir -p "$OUT/$id/$(dirname "$rel")"
    cp -p "$f" "$OUT/$id/$rel" 2>/dev/null || true
  done < "$LIST"
  [ -f "$mp/EFI/OC/config.plist" ] && cp -p "$mp/EFI/OC/config.plist" "$OUT/$id-config.plist" 2>/dev/null || true
  ls -la "$mp/EFI/OC" > "$OUT/$id-EFI-OC-listing.txt" 2>&1 || true
  diskutil unmount "$id" >/dev/null 2>&1 || true
  rmdir "$mp" 2>/dev/null || true
done
echo "已收集到：$OUT"
cat "$OUT/files.txt"
