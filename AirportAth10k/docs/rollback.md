# 回滚

## 症状

- 启动卡住/无限重启/panic；
- Wi-Fi 完全消失，且系统设置崩溃；
- `log show` 出现 `AirportAth10k`/`IO80211` panic；
- 卸载 kext 后仍有异常。

## 立即回滚（不进入系统）

1. 关机，插入**原 EFI** U 盘（或按住 `Option` 选择原启动项）。
2. 进入原 EFI 的 macOS。
3. 挂载 EFI 分区：

```sh
diskutil list
sudo diskutil mount disk0s1
```

4. 删除/移走：

```text
EFI/OC/Kexts/AirportAth10k.kext
EFI/OC/Kexts/Ath10kProbe.kext
```

5. 从 `config.plist` 的 `Kernel -> Add` 删除对应条目。
6. 如仍异常，清理 NVRAM：

```sh
sudo nvram -c
```

7. 重启，确认原 Wi-Fi/系统恢复。

## 恢复模式

如果无法进入系统：

1. 启动到恢复模式（`Command + R`）；
2. 打开终端，挂载启动盘 EFI；
3. 删除 kext 与 `Kernel -> Add` 条目；
4. 重启。

## panic 日志

- 位置：`/Library/Logs/DiagnosticReports/panic-*.panic`
- 用 `kextutil -a <address>` 或 `atos` 定位符号；
- 记录：panic 前最后一条 `Ath10k` 日志、`Ath10kStage`、`Ath10kLastError`；
- 附到 issue 前脱敏 SSID/BSSID/MAC。

## 不要做

- 不要用「删除整个 EFI」来解决问题（会丢失其它 kext 配置）；
- 不要在不清楚后果时关闭 SIP/AMFI；
- 不要在生产机上反复试错；
- 不要把 panic 循环当成「再启动一次就好」。

## 回滚后

- 用 `make check-refs` 确认参考项目未被修改；
- 把复现步骤、日志、构建版本记录到 `docs/test-log/`；
- 如果问题与新 kext 无关，检查是否同时注入了 `Ath10kMac.kext` 或其它 Wi-Fi kext。