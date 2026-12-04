# AGENTS.md — AirportAth10k AI 协作规范

本文件给所有 AI coding agent 使用。开始任何修改前先读完本文件。

## 1. 项目目标

在 Samsung NP800G5M-X06CN（macOS 15.7.5 / x86_64）上，为 QCA9377
（PCI `168c:0042`，subsystem `144d:4133`）实现**原生 Wi-Fi**：

- 固件启动链（PCIe / target / BMI / board / OTP / firmware）；
- HTC / WMI / HTT；
- 扫描、关联、WPA2、数据面；
- 最终接入 IO80211 / WCL，让系统菜单栏、airportd 直接使用。

不是做 Ethernet 风格的旁路驱动，也不是复用 Ath10kMac 的私有 App 通道。

## 2. 目录边界（硬性）

真实开发目录：

```text
/AirportAth10k
```

只读参考项目：

```text
/Ath10kMac
/itlwm
```

规则：

- 只能修改 `AirportAth10k/` 内的文件。
- `Ath10kMac/`、`itlwm/` 只允许读取、搜索、编译期引用头文件。
- 严禁修改、格式化、删除、移动、重命名参考项目中的任何文件。
- 需要移植时先复制到本项目（例如 `src/m3/port/`），在副本上适配。
- `make check-refs` 仅是**可选的参考目录完整性审计**，不是构建、单测、CI 或提交的前置条件；不得因参考目录缺少文档、CI workflow、issue template、`.git` 元数据或其他非构建文件而阻断开发。禁止为了让该审计通过而修改参考快照或擅自补齐参考仓库文件。
- `Ath10kMac/` 与 `itlwm/` 两个外部项目本体只供阅读和查证，不作为本项目的构建目标，不运行它们自己的构建流程，也不把它们的工作流/测试纳入 `make check`。本项目内 `refport/` 是已纳入本项目版本管理的移植工作区，属于 `AirportAth10k` 自身源码；Sequoia 生产目标从这里构建，legacy ABI 头文件也优先使用 `refport/itlwm/include`，不读取外部只读参考目录 `../itlwm/`。不要把两者混为一谈。
- 若构建确实需要独立 SDK（例如 MacKernelSDK 的 headers/libkmod），必须明确依赖的是具体 SDK 文件，而不是 Ath10kMac 项目源码；缺少实际必需的 SDK 文件时，才由对应构建目标报错。外部 `itlwm/` 的普通源文件、文档和 workflow 不得成为构建输入。

## 3. 当前状态（以 docs/PROGRESS.md 为准）

已完成（BootProbe 真机验证，2026-11-29）：

- M1：firmware / board / OTP / HTC READY / WMI READY；
- M2：WMI scan / HTT RX / BSS 解析 / ScanCache；
- M3：VDEV_CREATE/START、PEER_CREATE/MAP、802.11 auth/assoc；
- WPA2：EAPOL msg1/2/3/4、PTK/GTK 安装、peer authorize；
- 内核 crypto：HMAC-SHA1 / PBKDF2 标准向量通过。

下一阶段：

- 把 BootProbe 已验证链路迁入正式 WCL/IO80211ControllerV2；
- 实现 HTT RX_IND、Ethernet 收发、DHCP/ARP；
- 接入 airportd / 系统菜单栏，提供真实网络接口。

正式移植工作区：

```text
src/m3/port/
├── Ath10kConnection.hpp
├── Ath10kRxSetup.hpp
├── Ath10kRX.hpp
├── Ath10kNetwork.cpp
├── include/
└── shared/
```

## 4. 构建与验证

```sh
cd /Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/AirportAth10k

make check          # 宿主机测试 + ABI/编译检查
make check-refs     # 可选：参考目录完整性审计，不是构建前置条件
make bootprobe-firmware
```

部署（不自动重启，重启由用户执行）：

```sh
sudo sh scripts/deploy-efi.sh --disk disk0s1 --allow-internal \
  --add-config --disable-conflicts --yes \
  build/stage-firmware/Ath10kBootProbe.kext
```

部署前注意：

- `build/stage-firmware/` 可能被 root 拥有；先
  `sudo chown -R 501:20 build/stage-firmware build/obj/boot-fw build/Ath10kBootProbeFirmware.kext`
  再 `ditto`，否则会静默部署旧二进制。
- 部署会备份到 `EFI/OC/AirportAth10k-Backups/<timestamp>/`。
- 部署脚本不会自动重启；不要擅自替用户重启，除非用户明确要求。

### 4.1 本机免密部署（可选）

不在仓库、AGENTS.md 或日志中保存 sudo 密码。需要免密时使用一次性安装的
窄范围 sudoers 规则：

```sh
# 仅首次，需要管理员授权
sudo sh scripts/install-deploy-sudoers.sh

# 日常部署（先 make bootprobe-firmware）
./scripts/deploy-latest.sh
```

- root 入口固定为 `/Library/PrivilegedHelperTools/airportath10k-deploy`，
  只部署 `build/stage-latest/Ath10kBootProbe.kext`，不接受任意命令；
- `/etc/sudoers.d/airportath10k-deploy` 只授权当前用户执行该入口；
- `deploy-latest.sh` 会把当前构建放入新的 `build/stage-<timestamp>/` 并切换
  `build/stage-latest` 符号链接；
- 修改 `scripts/deploy-efi.sh` 后需重新运行安装脚本，root 侧才会更新；
- 该入口等价于“受限 root 部署能力”，不要把未经审查的 kext 放入
  `build/stage-latest/`。

## 5. 真机调试接口

用户态工具：

```sh
sudo ./build/ath10k-diag prepare
sudo ./build/ath10k-diag scan
sudo ./build/ath10k-diag connect <ssid> '<password>'
sudo ./build/ath10k-diag auth
sudo ./build/ath10k-diag auth-wait
```

- `prepare` 是幂等的，封装已调通前置链路；不要重复逐项测试 status/echo/wmi-init/htt-version/htt-rx。
- 已调通点不写进新的 frontier 测试脚本。
- 查看属性必须查 **provider 节点**：

```sh
ioreg -l -p IOService | grep -A650 'pci168c,42' | grep 'Ath10k'
```

不要只查 `ioreg -c Ath10kPciDevice`，那里只有 service 属性。

## 6. 硬件/协议关键事实

- 芯片 ID：`0x003821ff`（rev 1）。
- BAR0 2 MiB；target 唤醒/冷复位/初始化顺序参考 Ath10kMac。
- target init 轮询必须写 `0x003a008 = 0x0007fc00`。
- `RTC_STATE=0x800`，`FW_INDICATOR=0x3a028`，`CORE_CTRL=0x3a000`。
- BMI 使用 CE0/CE1；CE7 用于 init_config。
- firmware 必须按 BMI LZ stream 下载到 `0x1234`，flush 0，再做 BMI_GET_TARGET_INFO。
- firmware 回读长度按 4 字节向上取整。
- HTC READY：CE1 `CE_CTRL1` DMAX=2048；先 arm buffer 再 BMI_DONE。
- WMI：endpoint 2，max 1784；WMI TX=CE3，WMI RX=CE2；HTT TX=CE4，HTT RX/CE1。
- WMI 事件：1=SERVICE_READY，3=SERVICE_AVAILABLE；WMI INIT 响应 event 2/TLV 35 带 MAC。
- WMI credit 必须从 HTC trailer credit report 回收；发送前检查 credit。
- `kScanPlan` 只支持 1–13 和 5G 信道；不要把 14 加进扫描列表，否则 builder 返回 0。
- 扫描结果走 HTT RX → WMI MGMT 0x7001 → `parseBeaconOrProbe()`。
- 802.11 auth/assoc 走 HTT TX；管理帧 HTT 命令中 `f[20]=0xffff`（无 fragment list）。
- 参考 `buildConnectionWMI` 生成的 VDEV_START/PEER_CREATE 帧与当前实现已逐字节一致；不要再改这些帧"碰运气"。

## 7. 代码规范

- C++17，kext 使用 `-fapple-kext -fno-exceptions -fno-rtti -mkernel`。
- 不修改参考项目；移植代码放 `src/m3/port/` 或本项目新目录。
- 保持最小变更；一次只解决一个可验证问题。
- 关键链路打日志/属性，但不要在日志、属性、文档、提交中写入 Wi-Fi 密码、密钥、EAPOL 内容。
- 密码只允许通过 IOUserClient 结构体运行时传入，不落盘、不打印。
- 新增 public/复杂逻辑加中文注释。
- 修改构建后同步检查 Makefile 的对象列表和 include 路径，避免未解析符号导致 OpenCore 跳过 kext。
- 新增文件后同时检查：链接符号、Info.plist 版本、`kmod_info` 版本、部署 stage 版本。

## 8. 调试原则

1. 先复述现象，再看 ioreg/日志，不猜。
2. 任何失败先找明确 error 属性；没有就补诊断，不要连续盲改。
3. 一次只改一个变量；部署后确认加载的是新版本（`kmutil showloaded`）。
4. 如果 kext 未加载，先查：
   - `kmutil showloaded --list-only | grep -i Ath10k`
   - `kmutil print-diagnostics --bundle-path ...`
   - `nm -u ...` 是否有未解析符号
   - `kmutil clear-staging`
5. 如果 CE ring 非 idle，先重启或恢复状态，不要在旧 ring 上反复发命令。
6. 不要伪造“已连通”“已扫描到”等结果；没有真机输出就明确写未验证。

## 9. 文档与交付

- 进度更新到 `docs/PROGRESS.md`。
- 常规提交/交付验证以 `make check` 和目标专项测试为准；`make check-refs` 仅在主动审计参考目录是否被改动时手动运行，不得作为 `make check`、CI 或提交门禁。
- 重大设计/移植计划更新到 `docs/m3-port-plan.md`。
- 测试脚本只保留当前 frontier；已调通点封装进 `prepare`。
- 部署/回滚命令写入文档。
- 交付前运行 `make check` 和对应专项测试；`make check-refs` 不属于交付门禁，仅在主动审计外部参考副本时选用。

## 10. 当前下一步

优先正式移植，而不是继续 BootProbe 探测：

1. `Ath10kRxSetup.hpp` 的 `parseHTTSetup` / peer-map / CE1 runtime；
2. `Ath10kConnection.hpp` 的 Peer / Auth / Assoc / PeerAssoc 状态；
3. HTT TX completion；
4. WPA2 EAPOL/key install；
5. WCL/IO80211。

验收标准：

```text
connect ace13 -> PeerMapped=Yes
auth-wait -> AuthStatus=0
assoc -> AssocStatus=0
WPA2 -> authorized
```

## 11. 用户快捷回复约定

- 用户回复 `1`：表示已重启，直接继续真机验证（检查 `kmutil showloaded`
  版本 → `prepare` → `connect`），不要再询问是否重启。
- 用户回复 `2`：表示同意 agent 最近提出的建议，直接执行该建议并继续
  推进任务，不要重复确认同一件事。
- 用户回复 `0`：表示本次重启卡住/失败，已用备份 EFI 进入系统。此时必须
  立即停止当前实验性构建，先恢复已知可启动的 EFI（BootProbe 或最近
  验证过的版本），把失败版本、现象和回滚路径写入 `docs/PROGRESS.md`，
  不得再次部署同类 bypass/实验构建，直到用户明确同意。
- 这些数字只用于减少重启/方案确认的往返；不改变项目对密码、密钥、
  删除、外部目录写入等敏感操作的既有约束。
