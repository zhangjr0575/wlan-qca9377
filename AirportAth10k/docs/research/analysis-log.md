# 参考项目阅读记录

本文件记录在规划阶段实际阅读/检索的代码范围、关键发现和未决问题，便于后续 review 时复核。

## 1. Ath10kMac 覆盖范围

### 完整阅读/重点阅读

- `README.md`（中英文全文）
- `Makefile`
- `Ath10kMac.kext/Contents/Info.plist`
- `scripts/prepare-firmware.py`（全文）
- `firmware/prepared/QCA9377-144d-4133/manifest.json`
- `src/kext/Ath10kPCIDevice.hpp`（结构/成员）
- `src/kext/Ath10kPCIDevice.cpp`（probe/start/deferred probe、复位/唤醒、CE、BMI、OTP/固件、HTC/WMI 运行时、HTT RX）
- `src/kext/Ath10kHw.hpp`
- `src/kext/Ath10kTarget.hpp`
- `src/kext/Ath10kRegisterIO.hpp`
- `src/kext/Ath10kDMA.hpp`
- `src/kext/Ath10kCE.hpp` / `Ath10kCERing.hpp`
- `src/kext/Ath10kBMI.hpp`
- `src/kext/Ath10kPLL.hpp`
- `src/kext/Ath10kBoot.hpp`
- `src/kext/Ath10kHTC.hpp`
- `src/kext/Ath10kWMI.hpp`（INIT/扫描/radio/regdomain/事件）
- `src/kext/Ath10kConnection.hpp`（LinkStage/Disconnect/CSA、管理帧、VHT/HT、密钥 WMI）
- `src/kext/Ath10kBSS.hpp`
- `src/kext/Ath10kScanPlan.hpp`
- `src/kext/Ath10kRegulatory.hpp`（接口）
- `src/kext/Ath10kRX.hpp`
- `src/kext/Ath10kRxSetup.hpp`
- `src/kext/Ath10kRXRate.hpp`
- `src/kext/Ath10kMulticast.hpp`
- `src/kext/Ath10kPerformance.hpp`
- `src/kext/Ath10kFirmwareStats.hpp`
- `src/kext/Ath10kPower.cpp`
- `src/kext/Ath10kNetwork.cpp`
- `src/kext/Ath10kRuntime.cpp`
- `src/kext/Ath10kUserClient.cpp` / `Ath10kUserClient.hpp`
- `src/kext/kmod_info.c`
- `src/shared/Ath10kSupplicant.hpp`（全文）
- `src/shared/Ath10kSecurity.hpp`
- `src/shared/Ath10kControl.hpp`
- `app/Main.mm`（关键：PBKDF2/EAPOL/连接流程）
- `tests/` 下与协议/连接/安全/扫描/CSA/PS 相关的测试（通过测试文件反推行为契约）

### 关键结论

1. 启动链路完整：probe → start → deferred probe → cold/warm reset → CE → BMI → board/OTP/firmware → HTC READY → WMI INIT。
2. 32 位物理连续 DMA + 64 KiB CE4 ring 是主要硬件风险。
3. 连接状态机严格线性，管理帧由 host 发，固件做数据面/加密。
4. 四次握手在 App（`app/Main.mm` + `Ath10kSupplicant.hpp`），kext 只转发 EAPOL/装 key。
5. 扫描结果来自 WMI `MGMT_RX_EVENT 0x7001`，BSS 缓存 64 项、无老化。
6. 原生模式缺 IO80211/WCL/Apple 事件通道；`Ath10kNativeJoinObserver` 依赖的桥文件不存在。
7. `Ath10kSupplicant` 是纯 C++ 模板，可移入 kext；PMK 由上层给出，不需要 PBKDF2。

## 2. itlwm / AirportItlwm 覆盖范围

### 完整阅读/重点阅读

- `README.md`
- `AirportItlwm/AirportItlwm.hpp`（全文）
- `AirportItlwm/AirportItlwm.cpp`（init/probe/start/stop/associateSSID/setPTK/setGTK/setLinkStatus/eventHandler）
- `AirportItlwm/AirportItlwmV2.hpp`（类声明）
- `AirportItlwm/AirportItlwmV2.cpp`（createInterface/configureInterface/setLinkStatus/ioctl 分发/Skywalk 请求）
- `AirportItlwm/AirportItlwmInterface.hpp/.cpp`
- `AirportItlwm/AirportItlwmSkywalkInterface.hpp`（方法列表/默认 stub）
- `AirportItlwm/AirportItlwmSkywalkInterface.cpp`（init/getSSID/getRSN_IE/setRSN_IE/getSCAN_RESULT/getSUPPORTED_CHANNELS）
- `AirportItlwm/AirportSTAIOCTL.cpp`（ioctl 分发、setCIPHER_KEY、getSTATE、getSCAN_RESULT、setASSOCIATE、setDISASSOCIATE、getLINK_CHANGED_EVENT_DATA）
- `AirportItlwm/AirportVirtualIOCTL.cpp`（概览）
- `AirportItlwm/IOPCIEDeviceWrapper.hpp/.cpp`
- `AirportItlwm/AirportItlwmEthernetInterface.hpp/.cpp`
- `AirportItlwm/WCL/WCL.hpp`（协议/结构体/静态断言）
- `AirportItlwm/WCL/WCL.cpp`（扫描/关联/密钥/链路/国家码）
- `AirportItlwm/WCL/Sequoia-Info.plist`
- `AirportItlwm/Info.plist` / `AirportItlwm-Sonoma-Info.plist` / `AirportItlwm-Monterey-Info.plist`
- `include/Airport/*`（IO80211Controller/Interface/InfraProtocol/Skywalk/apple80211_ioctl/apple80211_var）
- `include/HAL/ItlHalService.hpp/.cpp`、`ItlDriverInfo.hpp`、`ItlDriverController.hpp`
- `itlwm/hal_iwx/ItlIwx.hpp`（类/回调/方法列表）
- `itlwm/hal_iwx/ItlIwx.cpp`（iwx_attach/net80211 回调注册/启动/固件/中断关键段）
- `itlwm.xcodeproj/project.pbxproj`（target、宏、部署目标、Info.plist）
- `itl80211/openbsd/net80211/*`（ic/状态机/扫描/节点/加密/输出，重点阅读）
- `itl80211/ItlDma.hpp/.cpp`、`compat.cpp`（DMA/bus_dma 概览）
- `scripts/fw_gen.sh`、`zlib_compress_fw.py`

### 关键结论

1. Sonoma 14.4+ 必须走 Skywalk/`IO80211InfraProtocol`；15.2+ 必须走 WCL/`IO80211ControllerV2`。
2. 15.2 Sequoia target 的宏：`AIRPORT_WCL`、`AIRPORT_VTD`、`IO80211FAMILY_V2`、`__IO80211_TARGET=__MAC_15_2`、`__PRIVATE_SPI__`，部署目标 15.2。
3. `USE_APPLE_SUPPLICANT` 只在 ≤Ventura target 定义；Sequoia/WCL 不做 Apple supplicant，WCL 只给 PMK/MSK，四次握手在驱动内。
4. `getSCAN_RESULT` 用 5/12 表示结束/空；Ventura+ channel flags 受限；`apple80211_key` 有 offset 断言。
5. WCL 是消息/管道协议，消息号（201/203/211/212/213/216/237 等）与结构体偏移是逆向 ABI，必须隔离。
6. net80211 是完整 host MLME；与 ath10k 固件 offload 模型冲突，不建议整套移植。
7. `ItlHalService` 只做生命周期/信息查询，不抽象数据面；新项目应设计更薄的 `Ath10kDriver` 门面。
8. 构建只用 x86_64；Apple Silicon 不适用。

## 3. 交叉验证的关键事实

| 事实 | Ath10kMac | itlwm | 结论 |
| --- | --- | --- | --- |
| QCA9377 扫描结果来源 | WMI MGMT_RX | net80211 beacon/probe | 取 Ath10kMac |
| 管理帧发送 | host 构造，HTT TX | net80211 构造，iwx TX | 取 Ath10kMac |
| 加密 | 固件 CCMP/TKIP + host PN 门禁 | 固件 CCMP（TKIP 软件） | 取 Ath10kMac |
| 四次握手 | App | 驱动内 net80211（≤13 Apple supplicant） | 取 Ath10kMac 的 Supplicant 移入 kext |
| 密钥安装 | WMI `0x5009` | `ic_set_key` | 取 Ath10kMac |
| 原生接口 | 无 | 完整 | 取 itlwm |
| 原生事件 | 无 | `postMessage`/WCL | 取 itlwm |
| 15.2+ | 不涉及 | WCL 实现 | 取 itlwm，隔离适配 |

## 4. 未决问题（需要在 M1/M2 前确认）

1. 15.7.5 的 WCL 消息号/结构体是否与 itlwm 测试的 15.8 完全一致？
2. 目标机的 `IOMapper::copyMapperForDevice()` 是否返回非空？64 KiB CE4 ring 是否一次分配成功？
3. `IO80211ControllerV2` 的 `isCommandProhibited/handleCardSpecific` 在 15.7.5 上的实际行为。
4. `apple80211_capability_data` 在 15.7.5 的字节数（19 还是 21）？用 `scripts/check-io80211-abi.sh` 按目标头文件确认。
5. WCL join 的 32 B key 是 PSK 还是 PMK？从 `classifyLegacyAuth`/`validCipherKey` 看是 PMK/MSK；需在真机用日志/抓包确认。
6. 固件 `WLAN.TF.2.1-00021-QCARMSWP-1` 对 WMI `PEER_ASSOC`/`INSTALL_KEY` 的字段要求是否与 Ath10kMac 已验证的一致。
7. 目标机睡眠/唤醒时 PCIe 电源域是否支持重新初始化；是否需要 `IOPCIRoot` 特殊处理。
8. 是否有第二台同型号机器/第二个 AP 用于回归。

## 5. 复核方式

- 所有涉及行为/协议的结论都在正文给出 `文件:行号`。
- 关键布局用宿主机单测 + `static_assert` 锁定。
- 真机结论必须记录到 `docs/test-log/` 并附脱敏日志。
- 参考项目用 `make check-refs` 锁定，任何差异都要先解释再更新快照。