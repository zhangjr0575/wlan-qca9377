# CONTRIBUTING

## 语言

- 文档、提交信息、代码注释默认中文；技术术语保留英文。
- 日志用英文，便于 `log show`/社区检索；错误码用英文短横线格式（`firmware-timeout`）。

## 参考项目的铁律

1. `Ath10kMac/` 与 `itlwm/` **只读**。任何修改都必须拒绝。
2. 提交前运行 `make check-refs`，必须通过。
3. 从参考项目复制代码时，保留原文件头、版权与许可；在 `NOTICE` 中登记。
4. 不把 Apple 私有头文件、固件二进制提交到仓库；构建期引用。

## 代码风格

- C++17，内核态禁用异常/RTTI。
- 命名：
  - 类型 `PascalCase`；
  - 函数 `camelCase`；
  - 成员 `fXxx`（IOKit 类）/ `xxx_`（core 纯 C++）；
  - 常量 `kXxx`。
- 头文件用 `#pragma once`。
- 禁止在 core 层包含 IOKit；core 必须能宿主机编译。
- 禁止在中断 filter 中分配内存、打印大量日志、调用可能阻塞的 API。
- 所有错误返回 `Status`/`IOReturn`，禁止静默失败。

## 日志与隐私

- 禁止打印密码、PMK、PTK、GTK、EAPOL 内容。
- SSID/BSSID/MAC 在诊断日志中按需脱敏。
- `IOLog` 限速：同一错误不要在热路径重复打印。

## 提交信息

```text
feat: 添加 WMI SCAN_CHAN_LIST 编码器
fix: 修复 TKIP 组密钥 MIC 顺序
docs: 补充 Sequoia WCL 适配说明
test: 增加 ScanCache 老化用例
refactor: 拆分 BootSequencer 与 PciDevice
```

## 测试要求

- 修改 core：必须新增/更新宿主机单测，`make tests` 全绿。
- 修改 HAL/固件路径：必须有真机日志或 mock 测试；记录到 `docs/test-log/`。
- 修改 IO80211 接口：必须说明目标 macOS 版本、`__IO80211_TARGET`、ABI 断言。
- 修改固件/board：必须更新 `docs/firmware-baseline.json` 并说明来源。

## 分支与评审

- 主分支保持可编译、测试全绿。
- 大改动先写设计文档到 `docs/design/`，评审后再实现。
- 每个 PR 至少一名 reviewer；涉及硬件/安全/许可的改动需要额外 review。

## 禁止事项

- 伪造 PCI subsystem ID。
- 复用其他板卡的 board data/校准数据。
- 把用户密码/密钥写入日志、文档、测试向量（测试向量必须是公开的合成值）。
- 在未备份 EFI 的机器上测试。
- 直接修改参考项目来「让新项目编译」。应当通过 Makefile 变量/适配层解决。