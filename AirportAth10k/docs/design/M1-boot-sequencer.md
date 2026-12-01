# M1 设计评审：Boot Sequencer

> 状态：模板。M1 开始前由主驱动工程师补全并评审。

## 1. 目标

把 `Ath10kMac` 的 `probeTarget()` 启动链路移植为可恢复、可观测、可测试的 `Ath10kBootSequencer`。

## 2. 阶段列表

| # | 阶段 | 关键动作 | 超时 | 失败回滚 | 可观测属性 |
| ---: | --- | --- | ---: | --- | --- |
| 0 | PciReady | open/map BAR0/读 chip ID | 100 ms | close PCI | `Ath10kStage` |
| 1 | Wake | SOC_WAKE，轮询 RTC_STATE | 30 ms | 重试 1 次 | `Ath10kWakeUs` |
| 2 | ColdReset | GLOBAL_RESET 20 ms 高/20 ms 低 | 100 ms | 停止 | `Ath10kResetCount` |
| 3 | TargetInit | FW_INDICATOR bit1 | 3 s | 冷复位重试 | `Ath10kTargetInitMs` |
| 4 | WarmReset | SI0/CPU/CE 两遍 | 500 ms | 冷复位 | `Ath10kWarmResetPass` |
| 5 | CePipes | 8 个 CE 配置 | 200 ms | deinit | `Ath10kCePipes` |
| 5a | CeInitConfig | CE7 init_config persistent（pipe table/service map/EARLY_CFG_DONE） | 500 ms | 冷复位 | `Ath10kCeInitConfig` |
| 5b | WakeCpu | CORE_CTRL.CPU_INTR | 100 ms | 停止 | `Ath10kCoreCtrl` |
| 6 | BmiTargetInfo | GET_TARGET_INFO | 3 s | BMI quiesce | `Ath10kTargetVersion` |
| 7 | Board/OTP | board 上传 + OTP LZ | 5 s | quiesce | `Ath10kBoardSha` |
| 8 | Firmware | WLAN LZ + 回读 | 10 s | quiesce | `Ath10kFwSha` |
| 9 | HtcReady | BMI_DONE + CE1 READY | 3 s | quiesce | `Ath10kHtcCredits` |
| 10 | WmiInit | WMI INIT + host memory | 5 s | 重新 HTC | `Ath10kWmiReady` |

## 3. 状态机

```text
PciReady
  → Wake → ColdReset → TargetInit → WarmReset → CePipes
  → CeInitConfig → WakeCpu → BmiTargetInfo → BoardOtp → Firmware
  → HtcReady → WmiInit
  → Ready
任何阶段失败 → Rollback(stage) → PciReady（可重试）
DMA 所有权不确定 → Quarantine（禁止释放，要求重启）
```

## 4. 关键决策

- 是否保留 CE7 诊断？建议移到 `probe` 构建，不进入产品路径。
- 是否在失败时冷复位？建议：阶段 1–5 可冷复位重试一次；阶段 6–10 只 quiesce，不反复下载固件。
- 是否保留 `_otpAttempted` 等一次性布尔？建议改为 `Stage` + `lastError`，允许显式 `reset()`。
- 日志：每阶段一行 Info；失败时附 CE 快照/credit/FW indicator。

## 5. 测试

- `tests/test_boot_sequence.cpp`：mock HAL，验证阶段顺序、超时、回滚。
- 真机：`make probe` 先验证 PciReady；M1 再用 USB EFI 验证到 WmiReady。
- 失败注入：每阶段 mock 返回 Timeout/Rejected，验证状态机不越级、不重发 BMI_DONE。

## 6. 待办

- [ ] 细化每阶段的寄存器/函数映射（引用 `Ath10kPCIDevice.cpp` 行号）。
- [ ] 定义 `Status` → `IOReturn` 映射。
- [ ] 定义诊断属性列表（不超过 30 个）。
- [ ] 评审 DMA quarantine 的释放策略。
- [ ] 评审电源管理交互（睡眠时 stop，唤醒时 boot）。