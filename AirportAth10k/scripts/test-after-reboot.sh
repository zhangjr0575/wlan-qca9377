#!/bin/sh
# 重启后只测试当前 frontier；已调通阶段由 prepare 汇总执行，不再逐项测试。
set -eu
cd "$(dirname "$0")/.."

if ! /usr/bin/kmutil showloaded --list-only 2>/dev/null | grep -q 'io.github.airportath10k.Ath10kBootProbe'; then
    echo "ERROR: Ath10kBootProbe not loaded"
    exit 1
fi

echo "== prepare: 已调通链路（静默前置） =="
sudo ./build/ath10k-diag prepare

echo "== frontier: scan BSS =="
sudo ./build/ath10k-diag scan

echo "== BSS =="
ioreg -l -p IOService | grep -A400 'pci168c,42' | \
    grep -E 'Ath10kDiagScanBssCount|Ath10kDiagScanCacheCount|Ath10kDiagScanCacheShown|Ath10kDiagScanCacheRejected|Ath10kDiagScanError' || true
ioreg -l -p IOService | grep -A400 'pci168c,42' | \
    grep -E 'Ath10kDiagScanCache[0-7]" =' | \
    sed -E 's/.*"Ath10kDiagScanCache([0-9])" = "(.*)"/  \1: \2/' | \
    grep -v '^  [0-9]: $' || true
