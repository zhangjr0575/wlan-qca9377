#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 采集 AirportAth10k 诊断信息到桌面。需要 sudo 读取内核日志时请自行加 sudo。
# 输出可能包含 SSID/BSSID/MAC/IP，请在分享前脱敏。

set -eu

OUT=${1:-"$HOME/Desktop/airportath10k-diag-$(date +%Y%m%d-%H%M%S).txt"}

{
    echo "== AirportAth10k diagnostics =="
    echo "date: $(date)"
    echo "system: $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
    echo "kernel: $(uname -a)"
    echo

    echo "== ioreg: AirportAth10k =="
    ioreg -r -l -c AirportAth10k 2>/dev/null || true
    echo

    echo "== ioreg: Ath10kPciProbe =="
    ioreg -r -l -c Ath10kPciProbe 2>/dev/null || true
    echo

    echo "== loaded kexts =="
    kmutil showloaded --list-only 2>/dev/null | grep -i -E 'ath10k|airportath' || true
    echo

    echo "== interfaces =="
    ifconfig -a 2>/dev/null || true
    echo

    echo "== routes =="
    netstat -rn 2>/dev/null | head -60 || true
    echo

    echo "== airport info =="
    system_profiler SPAirPortDataType 2>/dev/null || true
    echo

    echo "== recent kernel log =="
    log show --last 10m --style compact \
        --predicate 'process == "kernel" AND eventMessage CONTAINS "Ath10k"' 2>/dev/null || true
    echo

    echo "== panic reports (paths only) =="
    ls -1 /Library/Logs/DiagnosticReports 2>/dev/null | grep -i -E 'panic|ath10k' || true
} > "$OUT" 2>&1

echo "Wrote $OUT"
echo "Review and redact SSID/BSSID/MAC/IP before sharing."