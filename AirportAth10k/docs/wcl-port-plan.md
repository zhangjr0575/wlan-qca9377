# WCL / IO80211ControllerV2 移植计划

目标：在 macOS 15.7.5 上把 BootProbe 已验证的 QCA9377 链路接入系统
Wi-Fi（airportd / 菜单栏），最终提供扫描、WPA2 关联、DHCP/ARP 数据面。

## 当前进度

- [x] `make v2`：最小 `AirportAth10kV2 : IO80211Controller` 骨架可编译；
- [x] ABI 按 `__IO80211_TARGET=__MAC_15_2`、`AIRPORT_WCL`、
  `IO80211FAMILY_V2` 编译；
- [x] V2 骨架纳入 `make check`（仅编译，不部署）；
- [x] `AirportAth10kPciWrapper` provider 骨架（wrapper 匹配 PCI，
  controller 匹配 wrapper）；
- [x] WCL `ConnectionEvent` / `LinkStatusEvent` 编码与 host 测试；
- [x] `AirportAth10kEthernetInterface` provider shim（getProvider
  attach 后指向 Skywalk interface）；
- [x] `AirportAth10kSkywalkInterface : IO80211InfraProtocol` 骨架：
  190 个纯虚方法 stub，getCHANNEL 已接本地状态，setMacAddress 生效；
- [x] controller `start` 创建 Skywalk interface，调用
  `init(provider, mac)` / `attach` / `start`；
- [x] controller 增加 `initRegistrationInfo` / `mExpansionData` /
  `deferBSDAttach` / BSD interface 注册流程（编译级）；
- [x] V2 真机首次加载：wrapper 附着，但
  `IO80211Controller::start fails`；已补 CC logger/fault reporter，
  并加入 `com.apple.driver.corecapture` 依赖；真机确认 CC logger/
  fault reporter 创建成功，但 `IO80211Controller::start` 仍失败；
  已补 `getWorkQueue` 与 `getLogPipes`（log/datapath/snapshot）；
  仍失败，继续补 `getHardwareAddress`/`getFeatures`/vendor/model 等
  Ethernet override；同时输出 wrapper/controller 的
  `Ath10kWrapperWorkLoop`、`Ath10kV2WorkLoop`、`Ath10kV2WorkQueue` 诊断。
  反汇编 `IO80211Controller::start` 确认：失败发生在它调用的
  `super::start(provider)`（vtable +0x5d0），不是 IO80211 后续校验；
  已给 wrapper 增加 `open()` 返回 true 的测试实现，仍未触发；
  反汇编确认失败发生在 `IONetworkController::start` 调用的
  `super::start`。0.2.0 直接调用 `IOService::start` 绕过，真机重启卡死，
  只能用备份 EFI 进入；已回滚 BootProbe 0.30.1。禁止再用该 bypass。
  进一步反汇编 `IONetworkController::start` 找到检查点：它会调用
  `getFeatures()` 并要求返回值非 0；此前返回 0，直接导致 start 失败。
  0.2.2 改为返回 `kIONetworkFeatureMultiPages`，但真机仍失败；
  说明 `getFeatures()!=0` 只是检查之一，后面还有 `setProperty` /
  `getWorkLoop` / `runPropertyAction` 等检查。
- 参考 `~/Desktop/vibe-coding/ath10Wlan`（只读）：它是 itlwm fork，
  通过 `AIRPORT_ATH10K` + `Ath10kHal` 已实现 WCL/net80211 全链路，
  文档记录 `en4 UP`、WCL 扫描/关联/数据面；其 `AirportItlwmV2::probe`
  最后返回 `super::probe(provider, score)`，硬件 bring-up 延迟 8 秒
  以避开 NVMe 初始化。
- 0.2.4 给 `getWorkLoop/getWorkQueue/getFeatures/getHardwareAddress/
  getLogPipes` 加日志后真机确认：这些 override **一个都没被调用**，
  `IO80211Controller::start` 在分发到我们方法之前就失败。说明问题不在
  少某个 override，而是 V2 ABI/vtable 或 provider 启动条件不匹配。
- 结论：停止继续修自写最小 skeleton，改用参考项目已验证的
  `AirportItlwmV2 + WCL + Ath10kHal` 架构，做成独立 target 后逐步接入
  本项目固件/board 数据。

## refport 基线（2026-11-29）

- 已把 `~/Desktop/vibe-coding/ath10Wlan/itlwm` 复制到本项目
  `refport/itlwm`（参考项目本身未修改）；
- 复制件补 `Ath10kMac` 符号链接后，`xcodebuild` 成功产出
  `AirportItlwm.kext`（M1d135 / 2.4.0）；
- 仅修改复制件的 bundle id 为
  `io.github.airportath10k.AirportAth10kRef`，以便本项目部署脚本接受；
- 已部署到 EFI（备份 `20261129-113758`），首次启动卡死。
- 分析：失败启动窗口没有 `Ath10kHal` 日志；`AppleNVMe Assert` 在随后
  成功启动的备份 EFI 上也出现，不能单独作为根因。`kernelmanagerd` 有
  `com.zxystd.AirportItlwm not found` 记录，需区分是旧 kmutil history
  还是 OpenCore 未加载 refport。
- 安全实验：refport 副本默认 `joinEnabled=false`、`scanDisabled=true`，
  bring-up 延迟从 8s 拉长到 30s。已重新部署（备份
  `20261129-114955`）；真机仍卡死，说明不是扫描/关联/bring-up 单独导致。
- 已收集到 EFI config：`Kernel.Add` 中 `Ath10kBootProbe.kext`
  指向 `Contents/MacOS/AirportItlwm`，条目 Enabled，路径正确。
- OpenCore 日志未生成：之前 `LogModules="*"` 可能把模块过滤空了；
  已改为删除 `LogModules`，并提供宽范围收集脚本
  `scripts/collect-opencore-all.sh`。
- 直接检查启动 EFI（disk0s1）发现：refport kext 已正确写入，
  `Kernel.Add` 指向 `Contents/MacOS/AirportItlwm`，但 **personality 的
  `CFBundleIdentifier` 仍是旧值 `com.zxystd.AirportItlwm`**，与顶层
  `io.github.airportath10k.AirportAth10kRef` 不一致。已修正并重建部署。
- boot-args 之前没有 `-v`，所以屏幕无详细输出；已补 `-v debug=0x100
  keepsyms=1`。

## 阶段

1. **V2 骨架**（进行中）
   - `AirportAth10kV2` 纯虚接口 stub；
   - `IOPCIEDeviceWrapper` provider；
   - 不加载硬件，不生成接口。
2. **WCL/Skywalk 接口**
   - `AirportAth10kEthernetInterface` provider shim；
   - `AirportAth10kSkywalkInterface : IO80211InfraProtocol`；
   - WCL 消息编解码（`src/airport/wcl/`）；
   - 先用 ScanCache 提供静态扫描结果，验证菜单栏出现。
3. **硬件接入**
   - 把 `Ath10kPciDevice` 的 BootProbe 初始化/连接链路抽成
     `Ath10kDriver` 门面；
   - V2 controller 的 `start/stop` 调用门面；
   - 复用已真机验证的 WMI/HTT/WPA2 状态机。
4. **数据面**
   - HTT RX_IND / RX 描述符消费；
   - Ethernet TX/RX、DHCP/ARP；
   - 链路事件、RSSI、速率上报。
5. **稳定性**
   - 睡眠/唤醒、重连、错误恢复、压力测试。

## 关键约束

- V2 与 legacy 不共用二进制；
- 不修改 `itlwm/`、`Ath10kMac/`；
- 所有 WCL 结构体偏移需要 `static_assert`；
- 未实现的方法返回 `kIOReturnUnsupported`，不能崩溃；
- 部署前必须保留 BootProbe 回滚路径。
