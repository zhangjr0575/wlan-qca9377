# HAL 层

M1 将把 Ath10kMac 的启动链路拆成：

- `Ath10kPciDevice`：IOPCIDevice 生命周期、BAR0、IRQ、电源。
- `Ath10kBootSequencer`：复位 → CE → BMI → board/OTP/firmware → HTC → WMI INIT。
- `Ath10kDma`：32 位物理连续 DMA。
- `Ath10kCe` / `Ath10kCeRing`：CE ring/doorbell/完成。
- `Ath10kBmi` / `Ath10kHtc` / `Ath10kWmiTransport`：传输层。
- `Ath10kFirmware`：SGMT/board/OTP 校验。

当前 M0 只提供 `probe/Ath10kPciProbe.cpp`（只读诊断）。M1 的实现必须：

- 每阶段超时/回滚；
- 失败不重发 BMI_DONE；
- DMA 不确定时进入 quarantine，禁止释放；
- 发布不超过 30 个关键 IORegistry 属性；
- 保留 `Ath10kMac` 的逐段 DMA 校验与 TKIP MIC 顺序修复。
