# AirportAth10k

面向 **Qualcomm Atheros QCA9377（PCI `168c:0042`，subsystem `144d:4133`）** 的 macOS 原生 Wi-Fi 驱动项目。

目标平台：Samsung NP800G5M-X06CN / macOS Sequoia 15.7.5（24G624）/ Intel x86_64。

> 当前状态：**Sequoia 原生扫描已在真机验证，关联与数据面仍在推进**。2026-11-30 的 M1d142 验证中，CoreWLAN 已能返回 12 个网络且未观察到新增 panic；尚未完成关联、稳定 WPA2 数据传输与 DHCP 验收。正式生产路线为 `AirportItlwm-Sequoia + WCL + Skywalk + Ath10kHal`。详见 [PROGRESS.md](docs/PROGRESS.md)。

## 开发目录与参考项目（必须遵守）

本项目的真实开发目录：

```text
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/AirportAth10k
```

两个只读参考项目：

```text
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/Ath10kMac
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/itlwm
```

**硬性要求：**

- 只能在 `AirportAth10k/` 内修改代码、脚本和文档；
- 严禁修改、格式化、删除、移动、重命名 `Ath10kMac/` 和 `itlwm/` 中的任何文件；
- 两个参考项目只允许读取、编译期引用头文件、复制代码到 `AirportAth10k/` 后再适配；
- 需要移植的代码先复制到本项目（例如 `src/m3/port/`），不得直接在参考项目上改；
- 提交前运行 `make check-refs`，确认参考项目未被改动。
仓库包含完整的架构设计/移植映射/开发计划、可编译的 IO80211 适配骨架、只读 PCI 诊断 kext、唤醒/冷复位/chip ID 复核 kext、寄存器/CE ring/BMI/HTC 编解码/32 位 DMA/固件 profile/启动状态机（均有宿主机测试或编译检查）、已移植并通过向量测试的 WPA2 四次握手，以及 Sequoia WCL 协议常量。**尚未实现**：真实 DMA/CE 传输、BMI over CE、HTC/WMI INIT、固件下载、扫描/关联/数据面。详见 [开发计划](docs/03-开发计划.md)。

## 这个项目要解决什么问题

参考项目 `Ath10kMac` 已经在同一块 Samsung 板卡上完成了 QCA9377 的固件下载、WMI/HTT 通信、扫描、WPA2-PSK 连接与双向流量，但 macOS 看到的是一个**以太网风格的网络接口**：扫描、选网、密码输入和四次握手都由配套 App 通过私有 UserClient ABI 完成。

`itlwm` / `AirportItlwm` 则实现了 Intel 网卡的**原生 Wi-Fi**：系统菜单栏、System Settings、airportd、扫描列表、关联/断开、链路事件都走 `IO80211Family` 的标准路径（WPA2 四次握手由驱动内的 net80211 完成；旧系统才使用 Apple supplicant）。

本项目把两者结合：

- 复用 `Ath10kMac` 已验证的 QCA9377 硬件/固件层（BAR0、CE、BMI、HTC、WMI、HTT、board data、OTP）；
- 复用 `itlwm` 已验证的 macOS 原生接口层（`IO80211Controller`、Skywalk/`IO80211InfraProtocol`、WCL、`apple80211` ioctl、链路/扫描事件）；
- 把「App + 私有 UserClient」替换成「airportd + 标准 IO80211」，最终得到系统原生 Wi-Fi 体验。

## 关键结论（先读）

1. **QCA9377 的固件已经完成了大部分 802.11 工作**：扫描、速率控制、聚合、CCMP/TKIP 加解密都由 firmware 负责；host 需要实现的是 WMI 命令编排、管理帧收发、密钥安装与 802.11 状态机，而不是完整的 mac80211。
2. **不要移植整套 OpenBSD net80211**。`itlwm` 的 net80211 是为 Intel 设备形态服务的，直接套到 ath10k 会与 firmware 的 offload 模型冲突。推荐「WMI 直连 + 精简 STA 状态机」，只借用 net80211 的数据结构与算法思想。
3. **Sequoia 15.2+ 的 WCL 路径要求驱动自己做 WPA2 四次握手**。与旧版 `USE_APPLE_SUPPLICANT` 不同，Sonoma/Sequoia target 不定义该宏；WCL 只把 32 字节 PSK/PMK 交给驱动（`installWCLKey` 只接受 PMK/MSK），四次握手由驱动完成。好消息是 `Ath10kMac/src/shared/Ath10kSupplicant.hpp` 已经是与 UI 无关的纯 C++ 模板（M1–M4、GTK、rekey、MIC），只需提供内核态 HMAC-SHA1/AES-128 后端即可复用；PMK 由 airportd 算好，驱动不需要 PBKDF2 和密码。旧系统（≤13）仍可走 Apple supplicant 路径。
4. **macOS 15.2+ 的关键难点是 WCL**。Sequoia 15.2 起原生 Wi-Fi 走 `IO80211ControllerV2` + `IO80211InfraProtocol` + WCL 消息通道，`itlwm` 的 `AirportItlwm/WCL/` 是目前可参考的完整实现；这是本项目最大的技术风险，必须单独设为里程碑。
5. **固件与板卡数据必须精确匹配**：Samsung 配置为 `WLAN.TF.2.1-00021-QCARMSWP-1`，WMI TLV op=4 / HTT op=3，target version `0x05020001`，API2 board 8124 B，SHA-256 `cb4aa479…`。不要伪造 subsystem ID，也不要复用其他板卡的校准数据。

## 目录结构

```text
AirportAth10k/
├── docs/                       设计与计划文档（先读 00、03）
├── kext/AirportAth10k.kext/    Info.plist（原生接口目标）
├── src/
│   ├── common/                 平台无关基础类型
│   ├── core/                   扫描缓存、WMI 编码器、WPA2 四次握手、驱动门面
│   ├── hal/                    PCIe/BAR0/复位/CE/BMI/HTC/DMA/启动状态机 + 内核 crypto
│   ├── firmware/               固件/board/OTP profile 校验
│   ├── airport/                IO80211Controller / Interface / Skywalk / WCL 适配
│   │   └── wcl/                WCL 协议常量、join 解码、static_assert
│   ├── probe/                  只读 PCI 诊断 kext（M0 可在真机验证）
│   └── kext/                   kmod_info
├── tests/                      宿主机单元测试
├── scripts/                    固件准备、IO80211 头文件同步、参考项目校验
└── Makefile
```

## 快速开始

前置条件：

- macOS + Xcode / Command Line Tools；
- 参考项目位于本仓库同级目录：`../Ath10kMac`、`../itlwm`；
- `../Ath10kMac/MacKernelSDK` 已初始化（本项目不复制 SDK，只在开发期引用）。

```sh
cd AirportAth10k

# 1) 校验两个参考项目未被修改（与创建项目时的快照比对）
make check-refs

# 2) 宿主机测试 + ABI/内核 crypto 编译检查 + Sequoia 生产 kext 构建验收
make check

# 3) 校验固件容器并生成 manifest（不写入参考项目）
make firmware

# 4) 编译只读 PCI 诊断 kext（M0 真机验证用）
make probe

# 5) 编译唤醒/冷复位/chip ID 复核 kext（M1，会复位设备；仅 USB EFI）
make bootprobe

# 6) 编译原生 Wi-Fi 适配骨架（当前为 macOS 14 旧接口路径，Sequoia 路径见文档）
make kext

# 7) 部署到 OpenCore EFI（需要 sudo；先用 --dry-run）
sudo sh scripts/deploy-efi.sh --disk diskXsY build/Ath10kProbe.kext --dry-run
sudo sh scripts/deploy-efi.sh --disk diskXsY build/Ath10kProbe.kext \
    --add-config --disable-conflicts
```

产物在 `build/` 下。**首次真机测试必须使用可恢复的 USB EFI，不要直接替换正在使用的内置 EFI。**

## 构建目标说明

| 目标 | 产物 | 用途 |
| --- | --- | --- |
| `make probe` | `build/Ath10kProbe.kext` | 只读诊断：匹配 `168c:0042`，打印 subsystem、BAR0、chip ID/revision、FW indicator、CE ring 寄存器。不做 DMA、不下载固件、不复位设备。 |
| `make bootprobe` | `build/Ath10kBootProbe.kext` | M1 前置诊断：映射 BAR0、唤醒、冷复位、等 target init、复核 chip revision。**会复位 Wi-Fi 设备**，不要与其它 Wi-Fi kext 同时加载。另有 `make bootprobe-bmi`、`make bootprobe-upload`、`make bootprobe-otp`、`make bootprobe-firmware` 四个逐级写入 target 的诊断 bundle。 |
| `make kext` | `build/AirportAth10k.kext` | 历史 legacy IO80211 适配骨架，不是 Sequoia 正式产物。 |
| `make production-sequoia` | `build/sequoia/Products/Release/Sequoia/AirportItlwm.kext` | 构建并验收实际生产的 `AirportItlwm-Sequoia` x86_64/WCL/Skywalk/Ath10kHal bundle；不部署、不加载。 |
| `make check-production` | 同上 | 仅运行 Sequoia 正式生产 kext 构建与 bundle 静态验收。 |
| `make tests` | `build/tests/ath10k-core-tests`、`build/tests/supplicant-selftest` | 扫描缓存、WMI 编码/INIT、寄存器、BMI、CE ring、HTC、固件 profile、启动状态机、WCL 协议、WPA2 四次握手向量。 |
| `make check` | 控制台报告 | 运行宿主机测试、legacy 构建、IO80211 ABI/内核 crypto 检查，并构建与验收 Sequoia 正式生产 bundle。 |
| `make firmware` | `build/generated/Ath10kPayload.hpp` | 从参考固件目录校验并生成内嵌 payload（M0 仅生成 manifest 与头文件）。 |
| `make check-refs` | 控制台报告 | 比对 `docs/reference-snapshot.sha256`，证明 `Ath10kMac/` 与 `itlwm/` 未被修改。 |

## 与参考项目的关系

- `Ath10kMac/`、`itlwm/` 是**只读参考**，本项目不修改其中任何文件。
- 本项目的新代码以 **GPL-3.0** 发布；从 `itlwm` 借鉴/移植的 glue 代码为 GPL-2.0-or-later，二者兼容。第三方版权声明保留在 `NOTICE` 与源文件头。
- QCA9377 固件按 Qualcomm Atheros 的独立条款分发；仓库不直接再分发固件二进制，构建时从参考目录读取并校验。发布二进制前必须阅读并保留固件许可与声明。

## 安全与风险提示

- 这是实验性内核扩展。加载第三方 kext 可能导致 panic、无法启动或 Wi-Fi 硬件进入异常状态。
- 始终保留可启动的 USB EFI 与当前 EFI 备份；首次测试不要直接改内置 EFI。
- 睡眠唤醒、固件崩溃恢复、DMA 隔离等路径尚未在真机验证。
- 本项目不承诺支持 WPA3/SAE、强制 PMF、802.1X、AP 模式、AWDL/AirDrop、DFS 主动使用、WoWLAN。

## 文档索引

| 文档 | 内容 |
| --- | --- |
| [00-项目总览与结论](docs/00-项目总览与结论.md) | 一页纸结论、可行性判断、工作量与推荐路线 |
| [01-参考项目解剖](docs/01-参考项目解剖.md) | Ath10kMac 与 itlwm 的架构、启动时序、关键文件与行号 |
| [02-目标架构](docs/02-目标架构.md) | 新项目的分层、线程/内存模型、核心接口与状态机 |
| [03-开发计划](docs/03-开发计划.md) | M0–M6 里程碑、任务分解、验收标准、排期 |
| [04-原生Wi-Fi适配](docs/04-原生Wi-Fi适配.md) | IO80211/Skywalk/WCL、ioctl 语义、WPA2 握手、链路事件 |
| [05-移植映射表](docs/05-移植映射表.md) | 逐文件「复制/改写/丢弃」映射与负责人建议 |
| [06-验证与风险](docs/06-验证与风险.md) | 测试矩阵、风险登记、回滚与合规 |
| [07-第一周行动清单](docs/07-第一周行动清单.md) | 可直接执行的 bring-up 步骤 |
| [参考阅读记录](docs/research/analysis-log.md) | 两项目源码/文档覆盖范围、交叉验证与未决问题 |
| [2026-11-27 真机记录](docs/bringup/2026-11-27-host.md) | 目标机只读确认：PCI/BAR0/现有驱动冲突 |
| [OpenCore 部署](docs/install-opencore.md) | USB EFI、Kernel -> Add、一键部署脚本与回滚 |
| [Sequoia 生产构建](docs/PRODUCTION_BUILD.md) | 正式 Xcode scheme、SDK 路径、产物校验与构建边界 |
| [HTT RX ownership](docs/RX_OWNERSHIP_2026-12-01.md) | 显式 PADDR buffer ownership、DONE/回收安全边界与未完成事项 |