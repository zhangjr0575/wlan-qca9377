# AirportAth10k 项目进度（2026-11-29）

目标：Samsung QCA9377（168c:0042 / 144d:4133）在 macOS 15.7.5 上实现原生 Wi-Fi。

## 开发目录与参考项目（只读）

真实开发目录：

```text
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/AirportAth10k
```

只读参考项目：

```text
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/Ath10kMac
/Users/zhangjr/Desktop/vibe-coding/wlan-qca9377-dsh/itlwm
```

**硬性要求：**

- 只允许修改 `AirportAth10k/` 内的文件；
- `Ath10kMac/`、`itlwm/` 只能读取/参考，严禁修改、格式化、删除、移动或重命名；
- 需要复用时，先复制到本项目（如 `src/m3/port/`）再适配；
- `make check-refs` 必须保持通过。

## 当前总览与卡点（2026-11-29 18:55）

### 已打通

- QCA9377 固件加载、WMI/HTC/HTT、原生 `en4` 接口；
- WCL 扫描通路：驱动侧 `scan-bss-count=16`，WCL 曾收到
  `Scan Results (16)`；
- WCL 连接/四步握手：手动点 `2F` 可达
  `net80211-state=4`、`join-stage=7`、`peer-mapped=1`、
  `key-installed=2`、`peer-authorized=1`、`mgmt-rx-deauth=0`；
- 数据 TX 已恢复“以太网帧 + 固件 0x42/0x46”架构；
  `mbuf_pkthdr_len()+mbuf_copydata()` 修复链式 mbuf 截断后，
  `data-tx-last-len=474`，不再是首段长度；
- 固件断言 `firmware-crash=0`。

### 当前卡点

1. **面板“其他网络”间歇性为空**
   - 驱动扫描正常：`scan-bss-count=16`、`scan-feed-status=fed`；
   - WCL 日志在部分时刻有 `Scan Results (16)`，但用户打开面板时
     仍可能看不到其他网络；
   - 关联态（RUN）扫描已允许，`beginWCLScan` 不再依赖
     `F_BGSCAN`；仍需在“空列表发生瞬间”抓
     `WCL_SCAN_REQ`/`SCAN_REQ_FAILED`/`ScanDone` 时序，
     判断是 WCL 请求被 Busy/清理，还是 201 到达晚于用户观察。
2. **DHCP 拿不到地址**
   - `en4` 状态 active，但 `ipconfig getifaddr en4` 为空/169.254；
   - DHCP Request 已从 BSD 发出；TX `last-len=474`、`failed=2`，
     无固件崩溃；
   - 需确认 AP 是否收到加密后的 DHCP、以及 RX Offer 是否进入
     net80211/BSD（`rx-bsd-input` 统计目前不可靠）。
3. **连接生命周期仍有结构性风险（子代理复核）**
   - SCAN 迁移未完整走 net80211 的 `ic_mgtq/node/supp_state` 复位；
   - WCL 取消/超时未通知 HAL 取消 join；
   - `keyPairInstalled` 等累计计数被当当前连接布尔量；
   - `serviceDataQueue()` 仍缺独立串行锁；
   - VDEV_UP/PEER_AUTHORIZE 缺 SEC_IND 确认；
   - RX 缓冲默认不回收，长连可能 1023 帧后停摆；
   - mode2 EAPOL 未重注入 net80211。

### 当前构建

- 最近部署备份：`20261129-183719`；
- 关键配置：`kScanGapTicks=2`、`kWmiScanCollectMs=3000`、
  `kWmiScanDrainMs=200`；
- 数据 TID：`(portAuthorized && negotiatedWmmValid) ? 0 : 16`；
- 每连接清理：`VDEV_DOWN → PEER_DELETE → VDEV_STOP`，并复位
  portAuthorized/key 计数/dataSkip/rxDefer。

### 下一步优先级

1. 在空列表现场抓 WCL 扫描请求/完成日志，确认 Busy/时序；
2. 抓 DHCP 前后 `data-tx-last-len`、AP 侧是否收到，以及 RX
   `rx-data-frames/rx-bsd-input`；
3. 补 TX 串行锁与每连接 key 状态，消除 `ce4-busy`；
4. 实现 mode2 EAPOL 重注入与 RX 缓冲回收，保证长连。

## V2 0.2.0 启动失败事件（2026-11-29）

- 0.2.0 为绕过 `IONetworkController::start` 失败，直接调用
  `IOService::start(provider)`；真机重启卡住，用户只能用备份 EFI 进入系统。
- 结论：不要绕过 `IO80211Controller::start` / `IONetworkController::start`
  的初始化链；该 bypass 会产生不可用/卡死的启动状态。
- 处理后：恢复 BootProbe 0.30.1 作为安全 EFI；V2 真机实验暂停，直到找到
  满足 `IONetworkController::start` 的 provider 方案。
- 用户快捷回复 `0` 已写入 `AGENTS.md`：表示重启卡住、已用备份 EFI 进入。

## refport 基线跑通（2026-11-29 12:24）

- 卡死根因：复制参考 kext 后只改了顶层 `CFBundleIdentifier`，但
  `IOKitPersonalities` 里仍是 `com.zxystd.AirportItlwm`。OpenCore 注入后
  IOKit personality 与 kext 顶层 id 不一致，启动阶段卡死。
- 修正 personality id 为 `io.github.airportath10k.AirportAth10kRef` 后，
  真机正常启动：
  - `io.github.airportath10k.AirportAth10kRef (2.4.0)` 已加载；
  - 出现原生 Wi-Fi 接口 `en4`，真实 MAC `3c:a0:67:c7:91:1f`；
  - `ath10k-hardware-status = "wmi-ready"`、`ath10k-bringup-done = 1`；
  - 当前安全版 `ath10k-join-enabled=0`、`ath10k-scan-disabled=1`。
- 这是本项目第一次以 IO80211/WCL 原生接口形态挂载成功。
- 随后开启扫描：`ath10k-scan-rounds=7`、`ath10k-net80211-nodes=25`、
  `ath10k-scan-feed-status=fed`，`airportd` 已对 `en4` 发起 SSID/BSSID/
  capabilities 查询；WCL 扫描链路打通。
- 已开启 `joinEnabled`，菜单栏点选 `2F` 后 WCL 成功下发连接：
  - `join-request-seq=1`、`join-triggered=1`；
  - `mgmt-tx-completed=4`、`mgmt-rx-auth=1`，认证响应已收到；
  - 卡在 `PEER_CREATE(map)`：`join-peer-not-mapped`、`peer-mapped=0`、
    `peer-id=0xffff`，但 `join-cmd-peer-create-fails=0`。
  - 与 BootProbe 对照，BootProbe 等 peer-map 用 5s，参考实现只等 500ms；
    已把 `waitForPeerMapReply` 延长到 5000ms。
  - 复测：`ath10k-peer-mapped=1`、`peer-id=19` 出现过，但连接回退 SCAN
    后 `runJoinPrepare` 又无条件把 peer 状态清掉；固件对同一 BSSID 不会
    重发 peer-map，第二次点击就永远 `peer-not-mapped`。
  - 已实现同 BSSID peer 复用（`ath10k-peer-reused`），只有 BSSID 变化
    才重新 `PEER_CREATE`。
- 部署脚本发现严重问题：macOS 磁盘编号会交换，`disk0s1` 可能是
  Windows MSR/EFI；`deploy-refport.sh` 固定用 `disk0s1` 会部署错分区。
  本次已改用带 `EFI/OC/config.plist` 的 `disk1s1` 手工部署。
- 已把 BootProbe 的 CE1 raw peer-map 解析移植进 `Ath10kHal`：
  `pumpCE1PeerMapRaw()` 直接读 CE1 描述符/缓冲，解析 HTT type 3，
  记录 peer id/MAC，再 `htcRuntimeRepostRx()`；`waitForPeerMapReply`
  不再依赖 `wmiPumpOnce` 分发。构建通过。
- 部署时 EFI 已满（245MB 旧备份，剩余 5MB），复制 18MB kext 失败；
  已把旧备份移到 `build/efi-backups/20261129-125036/`（不删除），
  EFI 剩余空间恢复到 250MB，随后成功部署 raw peer-map 版本
  （备份 `20261129-125054`）。
- 真机 12:55：raw CE1 peer-map 生效，`peer-mapped=1`、`peer-id=51`；
  认证/关联响应到达，`assoc-resp-count=1`；EAPOL `seen=6/delivered=6`，
  `data-tx-eapol=2`，`key-pair=1`、`key-group=1`、`key-installed=2`、
  `peer-authorized=1`，WPA2 四步握手**已经完成**。
- 但 `net80211-state=2`（AUTH）、`rx-mgmt-delivered=0`，AP 随后
  deauth reason 6（class 2 frame from nonassociated station）。
  根因：WMI MGMT_RX 的认证/关联响应只被暂存，等下一轮扫描收尾才喂；
  连接状态中永远不会及时投递，net80211 进不了 RUN。
- 修复：`stageScanFrame()` 中 join 类管理帧在 `ic_state >= AUTH` 时
  立即 `feedScanFrameTo80211()`，不再暂存。已部署备份
  `20261129-125803`。
- 真机 12:58：net80211 进入 `RUN`，`join-stage=7`，WPA2 密钥/授权完成，
  `en4 status=active`；DHCP 请求能发出，但收不到 Offer/ARP Reply。
- 驱动侧 `data-tx-submitted=82`、`completed=8`、`failed=42`、
  `deferred=2782`，随后 `wmi-event-status=firmware-crash`。
- 怀疑 QoS 数据 TID 触发固件断言；已把非 EAPOL 数据退回 BootProbe
  验证过的 legacy data TID，部署备份 `20261129-130624`。
- 复测时连接未建立：`join-hist = "... peer-reused | join-trigger-cap |
  end-scan-no-bss"`。`kJoinMaxAttemptsPerRequest=1` 导致第一次
  `end-scan-no-bss` 后不再重试；已改为 3，部署备份
  `20261129-130958`。
- 随后出现 Wi-Fi 列表为空：`ath10k-scan-self-fused=1`、
  `scan-disabled=1`。电源重启/自动重连触发连续扫描失败后自熔断，
  且新 WCL 扫描请求不会复位。已增加“新 `ic_wcl_scan_seq` 时解除
  自熔断”，部署备份 `20261129-132145`。
- 点选“铁塔之巅”后：peer 复用成功，但 AP 连续 deauth reason 6；
  原因是 deauth 后固件 peer 已失效，代码仍复用旧 peer id。已在
  deauth 处理里清空 peer 缓存，部署备份 `20261129-132952`。
- Wi-Fi 列表只剩已知网络：`wcl-beacon-posts=311`，但
  `wcl-scan-result-pulls=0`，WCL 走 201 BeaconMetadata 路径。
- 反汇编 macOS 15.7.5 `IO80211BSSBeacon::setBeaconDataFromMsg` 确认：
  `BeaconMetaData` 的 flags 在 **0x3c**、SSID 在 **+6**、ssidLength 在
  **0x26**、BSSID 在 **0x29**，即 **0x40 布局**。之前改成 0x44 后只出现
  一个乱码 SSID，正是错位表现；已恢复 0x40 并部署备份
  `20261129-134114`。
- 尝试不重启热替换：`kextunload` 返回 `kext is in use or retained`，
  停 airportd/关 Wi-Fi 电源后仍无法卸载；只能重启加载 0x40。
- 0x40 重启后用 CoreWLAN 实时扫描：返回 7 个真实 SSID（2F、
  ChinaNet-VJ7R、嘻嘻嘻、铁塔之巅、ND-452609 等），说明驱动扫描
  正常；菜单仍只有已知网络，`wcl-beacon-last-ssid` 为空。
- 根因：`publishWCLBeacon()` 用 `node->ni_essid`，扫描节点偶尔
  `ni_esslen` 非 0 但 `ni_essid` 为空，201 消息 SSID 为空。已改为
  直接从 beacon/probe response 的 SSID IE(0) 填充，部署备份
  `20261129-135041`。
- 第一次打开菜单有网络、第二次消失：`publishWCLBeacon()` 的调用条件
  还要求 `scanPending`/SCAN；第一次 SCAN_DONE 把 scanPending 清掉后，
  后续扫描结果全部被丢弃。已改为扫描线程每喂一个 beacon 就上报，
  部署备份 `20261129-135506`。
- 对比上游 itlwm：本 fork 的 `AirportItlwm::fakeScanDone()` 只在
  scanSource 20s 超时后调用 `completeWCLScan()`；HAL 收到
  IEEE80211_EVT_SCAN_DONE 只置 scanCompleted，不立即收尾。结果每次
  扫描 pending 到 20s，airportd 期间清空列表。已改为 SCAN_DONE 事件
  里立即 `completeWCLScan()`，部署备份 `20261129-140130`。
- 仍只显示两个网络：`wcl-scan-pending=1`、`scan-finish-count=8 <
  scan-reqs=13`，后续扫描全被 busy 拒绝。已在 `beginWCLScan()` 中
  遇到新请求时重置 stale `scanPending`，部署备份 `20261129-140641`。
- 尝试停止 201 强制走 `getSCAN_RESULT`：WCL 没有回退，菜单完全无网络，
  实验失败，已恢复 201。
- 改为在 `publishWCLBeacon()` 缓存本次扫描的完整 201 消息，并在
  `finishWCLScan()` 发送 ScanDone 后重发全部缓存，避免 WCL 在新扫描
  开始时清空列表。部署备份 `20261129-142007`。
- 该实验导致 `wcl-scan-reqs=53 / finish=4`、`scanWorkRunning=0` 但
  pending=1，菜单完全无网络。已回退到与上游一致的扫描门禁/发布条件
  （保留 0x40 布局和 SSID IE 修复），部署备份 `20261129-142522`。
- 忘记 `2F`/`铁塔之巅` 后菜单恢复多网络，证明根因是 known-network
  auto-join 占用 joinPending。但用户点 `2F` 后，WCL 仍在 auto-join
  BSSID 64:09:80:12:5d:f4（铁塔之巅），deauth reason 6，说明 WCL
  内核侧还缓存着旧 known-network；plist 中已无该 SSID，需重启清缓存。
- 重启后点 `2F` 报“找不到该网络”。日志显示 airportd 扫描耗时
  10.65s，WCL `SCAN_MANAGER_STATE_ABORTED` 超时，随后清空扫描
  缓存。HAL 扫描窗口为 8000ms + 800ms drain，加上 setup 超过 WCL
  的 10s 预算。已缩短为 5000ms + 300ms，部署备份
  `20261129-144400`。
- 缩短后扫描 2.17s 完成，但 WCL 仍 `Scan Results (0)`：缓存重发放在
  `scanPending=false` 之后会被 WCL 丢弃。已改为在 `finishWCLScan()`
  里、**清 scanPending 之前**重发本次缓存的全部 201，部署备份
  `20261129-145117`。
- 真机 14:54：WCL `Scan Results (7/8)`，列表稳定；自动连上 2F，
  `net80211-state=4`、`join-stage=7`、`key-installed=2`、
  `peer-authorized=1`、`mgmt-rx-deauth=0`。WPA2 链路成功。
- 剩余数据面：DHCP 请求发出，但无 Offer/ARP Reply；
  `data-tx-submitted=73`、`completed=9`、`unconfirmed=64`、
  `failed=9`，随后 `join-status=firmware-crash`（`fw-crash-value=3`）。
- 诊断实验：把数据帧强制为明文 `0x46`（`secured=false`），用于区分
  “0x42 加密标志/密钥路径”与“HTT TX 描述符本身”触发固件断言。
  部署备份 `20261129-145951`，待复测 `fw-crash-value`。
- 明文实验：固件不再崩溃（`fw-crash-value=0`），但 DHCP 仍失败，
  说明崩溃由 0x42/加密路径触发。
- 随后出现间歇性系统 panic：
  `[data.kalloc.512]: element modified after free`，栈为
  `IO80211PostOffice::sendMail ← handleWCLEvent ← ieee80211_recv_probe_resp`。
  根因：`publishWCLBeacon()` 的 201 消息 `IOMalloc` 后立即 `IOFree`，
  IO80211 异步 `sendMail` 仍在写该 512 字节块。曾改为 256 槽固定
  消息池；后续按用户要求完整恢复上游 itlwm 扫描实现，池改动随
  `publishWCLBeacon` 一并回退。
- 上游 itlwm 对照后恢复四个函数：`beginWCLScan`、`finishWCLScan`、
  `completeWCLScan`、`publishWCLBeacon`、`getSCAN_RESULT`；只保留
  `setWCL_SCAN_REQ` 中递增 `ic_wcl_scan_seq` 供 HAL 预算复位。
  部署备份 `20261129-153224`。
- 恢复后仍出现“其他网络消失”：驱动扫到 16 BSS、WCL Scan Results
  5/8，但 auto-join 2F 卡在 `join-peer-not-mapped`，join 期间
  WCL 隐藏其他网络。移除 2F preferred 后扫描恢复；证明列表问题
  是 auto-join，不是扫描。
- 手动点击 2F：`join-stage=7`、`peer-mapped=1 (id 51)`、
  `key-installed=2`、`peer-authorized=1`、`net80211-state=4`、
  `mgmt-rx-deauth=0`，WPA2 手动连接完全成功。
- 数据帧仍为明文 `0x46` 诊断版：固件不崩，但 AP 丢弃明文数据，
  DHCP 拿不到地址。`0x42` 会让固件断言，说明固件把 0x42 当作
  “已加密的 802.11 帧”，而当前发送的是 802.3 以太网帧。
  下一步需要主机侧 CCMP + 802.11 数据头 TX，或找到固件加密开关。
- 实验版：授权后的普通数据先转成 802.11 数据帧（ToDS + LLC/SNAP），
  HTT flags 用 0x42（802.11），TID 0。目的验证 0x42 是否只代表
  “802.11 帧”而非“已加密”，以及固件是否会自行加密。
  部署备份 `20261129-155259`。
- 对照 itlwm `_iwm_start_task` 后改为调用 net80211 的
  `ieee80211_encap()`，不再手写 802.11 头；`sendMbuf()` 负责
  Ethernet→802.11，`submitDataFrame()` 只收 802.11 帧。
  部署备份 `20261129-155715`。
- 该版真机点 2F：peer map 成功但 join-stage 停在 3，
  `mgmt-rx-assoc-resp=1`、`key-installed=0`，WCL 10s 超时
  （`-3905`），未进入 EAPOL，因此还没测到数据面。
- 残留状态根因：itlwm 的 `iwm_newstate_task` 在状态下降时调用
  `iwm_run_stop`/`iwm_deauth`，显式删除固件 station/key；我们的
  `handleNewState(SCAN)` 只复位软件变量，固件里的 peer/vdev 仍在，
  再次 PEER_CREATE 不返回 peer-map，或复用旧 peer 被 reason 6 deauth。
- 参考 `Ath10kMac::buildDisconnectWMI` 移植：
  `PEER_DELETE(0x6002/tag98)`、`VDEV_DOWN(0x5007/tag94)`、
  `VDEV_STOP(0x5006/tag93)`；每次新连接前 `cleanupPreviousConnection()`
  清理上一轮 peer/vdev，部署备份 `20261129-161011`。
- 真机验证清理命令确实下发（dmesg：`PEER_DELETE ok` / `VDEV_STOP ok`），
  但清理占用点击后的 WCL 10s 预算，第二次仍 `Join retVal 0x3f1`。
- 改为 SCAN 回退时置 `cleanupPending`，由 join worker **异步**执行
  PEER_DELETE/VDEV_STOP，用户下一次点击前已清干净，部署备份
  `20261129-162050`。
- 真机：异步清理后 net80211 进 RUN、join-stage=7，但
  `rx-eapol-seen=6` 而 `tx-eapol-msg2=0`，AP 反复重发 msg1。
  判断 `ieee80211_encap()` 在 PTK 安装前给 EAPOL 置了 Protected 位，
  固件无密钥按加密帧丢弃。已在 `sendMbuf()` 中对
  `keyPairInstalled==0` 的 EAPOL 清除 Protected 位。
  部署备份 `20261129-162857`。
- 完整对照 itlwm RX 生命周期：`iwm_rx_frame` 对固件已解封装的
  802.3 帧走 `if_input()`；我们的 `serviceOneRxMpdu()` 把
  `mode==2` 直接丢弃（`rx-mode2-drops`）。DHCP Offer 很可能正是
  mode 2，所以只修 TX 永远拿不到地址。已新增
  `deliverRxEthernetFrame()`，用 `mbuf_list + if_input()` 投递，
  并发布 `ath10k-rx-mode2-delivered`。部署备份 `20261129-163243`。

## WCL/V2 阶段（2026-11-29 起）

- [x] `make v2` 最小 `AirportAth10kV2 : IO80211Controller` 骨架编译通过；
- [x] 按 `__MAC_15_2` / `AIRPORT_WCL` / `IO80211FAMILY_V2` 构建；
- [x] `make check` 纳入 V2 编译检查；
- [x] `AirportAth10kPciWrapper` 两段式 provider；
- [x] WCL `ConnectionEvent`/`LinkStatusEvent` 编码与测试；
- [x] `AirportAth10kEthernetInterface` + `AirportAth10kSkywalkInterface` 骨架；
- [~] controller 创建/启动 Skywalk interface，BSD registration 流程已
  编译通过；WCL 消息与硬件初始化待完成；
- [ ] 把 BootProbe 链路接入 V2 controller；
- [ ] 数据面 DHCP/ARP 与 airportd 验证。

计划详见 `docs/wcl-port-plan.md`。

## 里程碑：诊断链路全通（2026-11-29）

```text
connect ace13 -> PeerMapped=Yes   [0.25.9]
auth-wait     -> AuthStatus=0     [0.27.3]
assoc         -> AssocStatus=0    [0.27.3]
WPA2          -> authorized       [0.29.8 / 0.30.1]
```

BootProbe 已覆盖：BMI 固件启动、WMI INIT/SCAN、VDEV/PEER、HTT TX/RX、
802.11 auth/assoc、WPA2 4-way、PTK/GTK 安装与 peer authorize。
下一阶段是把这条链路迁入正式 WCL/IO80211ControllerV2 数据面。

## 当前版本

- 已部署：`Ath10kBootProbe 0.30.1`（安全回滚，2026-11-29 11:33）
- 真机已验证：`crypto-test=1`、WPA2 4-way 全通（0.30.1 复测）
- 部署脚本：[deploy-efi.sh](../scripts/deploy-efi.sh)
- 部署脚本不再自动重启，重启由使用者手动执行。

### 0.25.1 - 0.30.1 变更（真机已验证）

- 修复 `vdevStart()` 对 `ConnectionState` 整体 `memset` 导致
  `RegulatoryPolicy::country` 丢失、`regulatoryPower()` 返回 0、
  `VDEV_START` 构建失败（`Ath10kDiagVdevError=start-build`）的问题；
  重新填入世界默认域、HT/VHT 与 AP rates/capabilities。
- `httRxSetup()` 按参考 ABI 改为 2048 项 RX ring + 1023 个 2048 字节
  接收池；ring 前 1023 项指向池，其余为 0；`index=1023`。
- RX_RING_CFG/AMPDU 描述符使用 HTT endpoint 1（flags=4），并等待 CE4
  消费完成；任一步失败即返回错误，不再无条件设置 `fHttRxDone`。
- 新增诊断属性：`Ath10kDiagHttRxRingDone`、`Ath10kDiagHttAmpduDone`、
  `Ath10kDiagHttRxRingEntries`。
- 修复 bootprobe 各变体的 Makefile 依赖：`Ath10kPciDevice.cpp` 需要的
  ScanCache/WmiCodec/BssParser/DiagUserClient 现在会链接进 kext。
- 修复 auth 帧控制字节序（`b0 00`，此前误写成 `00 b0`）。
- peer-map 消费后立即重新挂接 CE1 下一项，保证后续 auth/assoc 响应可达。
- 0.25.2 真机已验证：`VdevStartStatus=0`、`HttRxRingDone=1`、
  `HttAmpduDone=1`，但 `PeerMapped=0`。
- 0.25.3 按参考补临时 VDEV create/delete/ECHO 屏障，并把真实
  `VDEV_CREATE` 提前到扫描前（`connect` 会自动执行幂等 `prepare`）。
  真机验证：warmup 完成、VDEV_START status=0，但 PeerMapped 仍为 0。
- 0.25.4 增加 PDEV_SET_PARAM(1/2/3/4) 的 chain mask/功率配置，并补充
  `Ath10kDiagPeerWait*` 收包诊断与 5 秒 peer-map 等待。
  真机验证发现 prepare 返回 0：`buildWMIRadio` 返回 bool 而非帧长，
  被误当成长度 1；0.25.5 改用固定 28 字节帧长。
- 新增免密部署入口：`scripts/deploy-latest.sh`（窄范围 sudoers，
  不保存密码）。
- 0.25.6：CE2/WMI 发送前按 HTC credit size 计算消耗并在不足时等待
  credit report；解析 HTC trailer credit record；WMI CE3 描述符 flags
  改为 endpoint 2 << 2；记录 CE1 首个 >=8 字节包（`PeerWaitFirst`）。
  真机验证：prepare 在 temp-delete 处 `no-credit`，说明 WMI credit
  report 走的是 CE1 控制包而不是 CE2。
- 0.25.7：在 warmup 的 temp create/delete 后主动排空 CE1 上的
  HTC 控制/credit 包并回收 WMI credit；peer-map 等待时也会消费
  <20 字节的 CE1 控制包并重新挂接。
  真机验证：仍在 temp-delete 报 no-credit，说明 CE1 排空未回收成功。
- 0.25.8：诊断阶段改为 credit 不足仍发送（记录 override 次数），
  并记录 CE1 排空看到的包字节/credit 值，先判断命令是否真的被固件丢弃。
  真机抓到 CE1 16 字节包：
  `00 02 08 00 08 0a 00 00 01 04 00 01 02 01 f8 06`，
  即 HTC trailer 中的 WMI credit report（endpoint 2, count 1）。
- 0.25.9：修复 `parseWmiCredits()` 把 trailer-present 误判为 bit0
  的问题（正确为 bit1/0x02），credit 回收链路终于对齐。
  真机首次成功：`PeerMapped=1`、`PeerId=232`、`PeerVdev=0`。
- 0.26.0：修复 M3 状态机漏掉 `onPeerCreated()` 导致 peer-map 已到但
  connect 仍返回 5 的问题；使用实际 peer id 推进到 Auth 阶段。
  真机验证：`connect result=1`、`M3Stage=auth`、`PeerMapped=1`。
- 0.26.1：auth 响应实际走 CE2 的 WMI MGMT event `0x7001`；auth 发送前
  arm CE2，`auth-wait` 解析 MGMT TLV 并从 auth 帧 offset 28 读取 status。
  真机仍 timeout（AuthWmiEvents 未确认）。
- 0.26.3：auth-wait 同时排空 CE1 上的 HTC credit/HTT completion 短包，
  避免 16 字节短包占住唯一 armed 槽；auth HTT TX 序列改用参考的
  `httSequence`（从 3 起）而不是 HTC tx 序号；新增 Auth WMI/CE1 诊断。
  真机抓到 CE1 20 字节包 `01 00 0c 00 00 35 00 00 0e ... 01 00 00 00 02 00 00 00`，
  即 HTT_MGMT_TX_COMPLETION：txId=1、status=2（NOACK）。
- 0.26.4：PDEV_SET_PARAM 的 TX/RX chain mask 从 1（单链）改为 3
  （QCA9377 双链，与 WMI INIT 的 requestedChainMask 一致）；auth-wait
  解析 mgmt TX completion 的 txId/status。
  真机验证：两个不同 AP 的 auth 仍是 `AuthTxStatus=2`（NOACK），
  说明不是 AP 特例，而是本机 TX/信道配置问题。
- 0.26.5：低 credit 等待时同时排空 CE1；新增 VDEV_START 的频率/
  center/phy mode/功率属性和目标 BSS 的 channel/rxChannel/RSN 诊断。
  真机：VdevStartFreq/Center=2447 正确；但 PhyMode=6152(0x1808)
  = VHT20@2.4GHz；目标 BSS 为 ch=8、rxChannel=9、RSN len=20、
  `supportsWPA2=0`，需进一步看 RSN IE。
- 0.26.6：2.4GHz BSS 不再启用 VHT（避免 VHT20@2.4G 导致 TX NOACK）；
  输出 `Ath10kDiagTargetRsn` 原始 RSN IE。
  真机验证：auth 成功！`AuthStatus=0`，`auth-wait result=1`。
- 0.27.0：修复 BSS RSN IE 存储格式（完整 id+len+payload），使
  `supportsWPA2`/`wpa2GroupCipher` 对真实 beacon 生效；新增 `assoc` /
  `assoc-wait` 命令，按参考构建 legacy assoc request（含 RSN IE），
  并从 WMI MGMT 0x7001 解析 assoc status/AID。
  真机：`TargetWpa2=1`；auth TX status=0（已 ACK），但重复 auth 时
  AP 不再回 auth response。
- 0.27.1：管理帧增加递增 sequence control（此前每次都 seq=0，AP 可能
  按重复帧丢弃）；auth-wait 统计 MGMT 子类型（auth/beacon/other），
  用于确认 auth response 是否真的到达。
  真机：ace13 仍是 TX ACK 但 0 个 auth MGMT（65 个 beacon）；
  换 ND-452609 后 auth 成功（AuthStatus=0）。说明 host auth 路径正常，
  ace13 热点侧状态/安全模式异常。
- 0.27.2：assoc 在 ND-452609 上 TX done（77 字节）但无响应；新增
  `Ath10kDiagAssocWmi*` 统计（beacon/assoc/other、mgmt status/len）。
  真机：`AuthWmiAuthCount=1` 但 `AuthResponse=0`，说明 auth response
  已到达，是 frame flags/解析条件过严。
- 0.27.3：MGMT flags 判断改为参考的 `(fc_flags & 0x47)==0`，并输出
  `Ath10kDiagAuthWmiMgmtFirst`，用于确认 auth 帧实际字节。
  真机：ND-452609 auth 成功，assoc 也成功：
  `AssocStatus=0`、`AssocAid=1`。
- 0.28.0：新增 `peer-assoc`（WMI 0x6005）和 `vdev-up`（WMI 0x5005）
  命令，使用参考 `buildConnectionWMI` 构建；assoc 后状态推进到
  PeerAssoc/Authorize/Up。
  真机：ND-452609 上 peer-assoc TX 132 字节、vdev-up TX 32 字节，
  WMI 发送均完成（尚无语义响应确认）。
- 0.28.1：新增 `eapol-scan`，扫描 HTT RX pool 的 DONE buffer 中
  0x888e EAPOL 帧，用于确认 4-way handshake 的 msg1 是否到达。
  真机：prepare 在 warmup echo 处偶发失败（VDEV_DELETE/credit 事件
  先于 ECHO 响应到达时 wmiEcho 直接返回 false）。
- 0.28.2：wmiEcho 改为持续排空非 ECHO 事件并重新挂接 CE2，直到
  超时；新增 `Ath10kDiagEchoEvents` 统计。
  真机：prepare/assoc/peer-assoc/vdev-up 正常；`eapol-scan` 在 HTT RX
  pool 中找到 EAPOL msg1（EapolCount=1）。
- 0.29.0：接入 WPA2：PBKDF2-HMAC-SHA1 PSK 派生、内核
  `Supplicant<KernelCrypto>`、从 HTT RX pool 提取 EAPOL、HTT data TX
  回 msg2/msg4、WMI 0x5009 安装 PTK/GTK、0x6004 授权；新增
  `wpa2` 命令。
  真机：ace13 connect 成功、`Wpa2=ready`，但 auth 仍是 TX ACK、
  `AuthWmiAuthCount=0`，AP 侧不回 auth response；WPA2 真机验证被此阻塞。
  热点关开并重启后 ace13 auth 成功（`AuthStatus=0`，响应从 HTT RX
  pool fallback 找到）；但该路径未置 `fAuthOk`，assoc 报 `auth-not-ok`。
- 0.29.1：`authWait` 在返回前统一置 `fAuthOk = found && status==0`，
  覆盖 WMI MGMT 与 HTT pool 两条响应路径。
  真机：auth 第 3 次重试成功（`AuthAttempts=3`），但 assoc WMI
  0x7001 无响应；`AssocWmiEvents=3`、`AssocWmiAssocCount=0`。
- 0.29.2：`auth-wait` 超时后自动重发 auth，最多 3 次。
- 0.29.3：`assoc-wait` 增加 HTT RX pool fallback，扫描 subtype 0x10
  的 assoc response 并解析 status/AID（与 auth 的 pool fallback 一致）。
- 0.29.4：`assoc-wait` 超时后自动重发 assoc，最多 3 次。
  真机：auth 第 1 次、assoc 第 1 次成功（`AssocStatus=0`、Aid=1）；
  peer-assoc/vdev-up TX 完成；`wpa2` 抓到 1 个 EAPOL 帧但
  `Wpa2Result=0`（Ignore）。
- 0.29.5：修正 EAPOL 入站 Ethernet 帧地址顺序为 DA=STA、SA=AP
  （supplicant 的校验顺序），此前写成 DA=AP/SA=STA 导致 Ignore。
  真机：auth/assoc 第 3 次成功；`wpa2` 收到 4 个 EAPOL 帧但仍
  `Wpa2Result=0`（Ignore），地址修复未解决问题。
- 0.29.6：输出 `Ath10kDiagWpa2EthFirst` / `Wpa2EthLength`，直接查看
  构造后的入站 Ethernet 帧。
  真机：dump 显示 EAPOL 起始偏移错误（“ANonce”里出现 STA/BSSID 和
  另一份 SNAP），说明扫描到了错误位置的 0x888e。
- 0.29.7：`wpa2` 开始前用当前目标重新 `begin`，并输出 supplicant
  `debugState`。
- 0.29.8：`extractEapol` 改为解析 802.11 data 头（FromDS 地址校验），
  优先使用 HTT RX 描述符 +300 的帧，再按地址匹配兜底，不再盲目扫描
  任意 `aa aa 03/88 8e`。
  真机：WPA2 4-way 全通！`Wpa2Frames=2`、`Wpa2Replies=2`、
  `Wpa2Result=2`、`Wpa2Ptk=1`、`Wpa2Gtk=1`、`Wpa2Authorized=1`；
  msg2/msg4 均通过 HTT data TX 发出（113 字节）。
- 0.30.0：auth/assoc 遇到非 0 status 时也自动重试（此前只对 timeout
  重试，AP 偶发 status=1 会直接终止）。
  真机：auth 第 2 次、assoc 第 3 次成功；但 WPA2 只发到 msg2
  （`Wpa2Replies=4`、`State=2`），AP 持续重发 msg1，未收到 msg3，
  说明 WPA2 仍有偶发失败，需查 M2 是否被 AP 接受。
- 0.30.1：新增 `crypto-test`，在内核态校验 HMAC-SHA1 和
  PBKDF2 标准向量，排除 PSK/PTK 派生的运行时问题。
  真机：`CryptoHmacOk=1`、`CryptoPskOk=1`；完整链路再次 WPA2 成功：
  `Wpa2Frames=4`、`Wpa2Replies=4`、`Wpa2Result=2`、`Wpa2State=3`、
  `Wpa2Ptk=1`、`Wpa2Gtk=1`、`Wpa2Authorized=1`。

## M1：固件启动链（已完成）

真机验证的 trace：

```text
probe-match
bar0-ok
wake-ok
cold-reset-ok
wake-ok
target-init-ok
bmi-pipes-ok
ce7-pipes-ok
init-config-ok
wake-cpu-ok
bmi-ok
hi-board-ok
board-upload-ok
otp-ok
firmware-ok
htc-services-connected
htc-setup-complete
wmi-ready-ok
```

关键实现：

- `0x003a008 = 0x0007fc00` PCIe IRQ mask；
- CE7 init_config（pipe_cfg/service_map/config_flags/hi_early_alloc/hi_option_flag2）；
- firmware 使用 BMI LZ stream 下载，flush address 0，再执行 BMI_GET_TARGET_INFO；
- firmware 回读长度按 4 字节向上取整；
- HTC READY 前 CE1 ctrl1 DMAX=2048，先 arm RX buffer；
- WMI SERVICE_READY event id 1 / TLV 32；
- WMI INIT event 2 / TLV 35，MAC OUI `3c:a0:67`。

实测：

```text
WmiLastEventId = 1
WmiReady = Yes
WmiStatus = 0
WmiRxBytes = 320
```

## M2：扫描与 ScanCache（已完成）

真机命令：

```sh
sudo ./build/ath10k-diag prepare
sudo ./build/ath10k-diag scan
```

实测：

```text
ScanEventId = 0x3001
ScanType = 2
ScanReason = 0
ScanTerminal = Yes
```

扫描结果链路：

```text
WMI SCAN_CHAN_LIST
→ WMI START_SCAN
→ SCAN terminal
→ HTT RX / CE1
→ WMI MGMT 0x7001
→ parseBeaconOrProbe()
→ ScanCache
```

实测 BSS：

```text
aa:28:39:7c:bf:34 ch=36  DIRECT-...
d4:84:09:4a:65:e6 ch=153 4F_5G
d6:84:09:6a:65:e6 ch=153 (隐藏)
d8:31:39:3f:a8:65 ch=40  CU_466b_5G
5c:de:34:5b:8c:c3 ch=157 CMCC-2n4m
```

## M3：连接状态机（进行中）

### 已完成的诊断能力

- VDEV_CREATE（WMI 0x5001，sequence 5）
- VDEV_START（等待 0x5001 response，status 0）
- PEER_CREATE（WMI 0x6001，sequence 11）
- Authentication HTT TX（802.11 open auth，HTT CE4）
- CE1 runtime RX slot arm
- HTT RX ring stage 4/5（RX_RING_CFG + AMPDU/AMPDU limit）
- `parseHttPeerMap()`（HTT T2H type 3）

### 当前阻塞

真机结果：

```text
prepare = 1
connect = 5
VdevStartStatus = 0
PeerCreateTx = Yes
PeerMapped = No
ConnectStage = peer-create
```

CE1/CE2 都没有 peer-map；HTT RX pool 有 DONE buffer，但没有 peer-map/auth。
`auth-wait` 因此一直失败。

已排除：

- VDEV_START 参数/状态；
- PEER_CREATE 帧字节（与参考 `buildConnectionWMI` 完全一致）；
- Authentication 帧/HTT TX 帧（与参考完全一致）；
- WMI sequence 5/10/11；
- CE1 slot 当前/下一个；
- WMI credit 回收（已实现）。

### 正式移植工作区

```text
src/m3/port/
├── Ath10kConnection.hpp   1612 行
├── Ath10kRxSetup.hpp      195 行
├── Ath10kRX.hpp           305 行
├── Ath10kNetwork.cpp      1278 行
├── include/               参考头文件
├── shared/                Ath10kSecurity/Supplicant
└── README.md
```

来源：Ath10kMac 只读复制，原工程未修改。

`0.25.0` 已接入参考 `Ath10k::buildConnectionWMI` 生成 VDEV_START/PEER_CREATE，
并补了 `M3Connection` 状态机、peer-map 解析和 CE1 runtime slot。

## 关键文件

- HAL/设备：[Ath10kPciDevice.cpp](../src/hal/Ath10kPciDevice.cpp)
- WMI 编解码：[Ath10kWmiCodec.cpp](../src/core/Ath10kWmiCodec.cpp)
- BSS 解析：[Ath10kBssParser.cpp](../src/core/Ath10kBssParser.cpp)
- 扫描缓存：[Ath10kScanCache.cpp](../src/core/Ath10kScanCache.cpp)
- M3 状态机：[Ath10kM3Connection.hpp](../src/m3/Ath10kM3Connection.hpp)
- 诊断用户态：[ath10k-diag.c](../tools/ath10k-diag.c)
- 诊断 IOUserClient：[Ath10kDiagUserClient.cpp](../src/kext/Ath10kDiagUserClient.cpp)

## 常用命令

```sh
sudo ./build/ath10k-diag prepare
sudo ./build/ath10k-diag scan
sudo ./build/ath10k-diag connect ace13 '12345678'
sudo ./build/ath10k-diag auth
sudo ./build/ath10k-diag auth-wait
```

## 部署

```sh
sudo sh scripts/deploy-efi.sh --disk disk0s1 --allow-internal \
  --add-config --disable-conflicts --yes build/stage-firmware/Ath10kBootProbe.kext
```

脚本会备份到 `EFI/OC/AirportAth10k-Backups/<timestamp>/`，不会自动重启。

## 下一步

1. 重启后确认加载 0.25.1，运行
   `sudo ./build/ath10k-diag prepare` 与 `connect ace13 '<password>'`；
2. 观察 `Ath10kDiagVdevError`、`Ath10kDiagHttRxRingDone`、
   `Ath10kDiagHttAmpduDone`、`Ath10kDiagPeerMapped`；
3. 若 peer-map 仍无：按 `Ath10kRxSetup.hpp` 补临时 VDEV
   create/delete/ECHO 屏障，再验证；
4. 之后 AUTH/ASSOC/PEER_ASSOC；
5. 最后 WPA2 EAPOL/key install；
6. WCL/IO80211 接口。

## 子代理复核（2026-11-29 16:45）

两个只读子代理分别审查 TX/RX 与 join 生命周期，确认并修复：

- TX 架构错配：QCA 参考实现 Ath10kMac 走“以太网帧 + 0x46/0x42 由固件
  转换/加密”，不是 net80211 encap + 主机 CCMP。已回退 sendMbuf 为
  直接提交以太网帧，`buildHTTPacket` 的 dataSecured 用 `secured`。
- paddr(0x12) 才是真机 RX 路径，mode==2 以太网帧原被丢弃；已在
  paddr 分支接 `deliverRxEthernetFrame()`。
- dataSkip 在密钥安装后无条件清空导致每批第 2..N 帧丢失；已删除该
  丢弃逻辑，缓存帧直接重发。
- join prepare 失败调用 defaultNewState(SCAN) 不会回调 ath_newstate；
  改为 handleNewState(SCAN)。
- 异步 cleanup 不持 joinLock；已加锁。
- cleanupPending 只看 joinTriggered/stage，固件 vdev/peer 残留时不会
  排队；改为只看固件状态。
- vdevStarted 只在 0x5001 回复后置位，回复超时泄漏 vdev；新增
  vdevStartIssued/peerCreateIssued，cleanup 依 issued 清理。
- EAPOL 诊断用错以太网偏移；已修正。

部署备份 `20261129-165120`。仍待处理：SCAN 迁移未走 net80211
`ieee80211_newstate` 的 mgtq/node/supp_state 复位（P0-2）、WCL
取消未通知 HAL（P0-5）、key 计数器跨连接复用（P1-1）等。

## 复核后修正（2026-11-29 17:07）

- 子代理确认 TX 应走“以太网帧 + 固件 0x42/0x46”，已回退 net80211 encap。
- paddr(0x12) 才是真机 RX 路径；mode==2 以太网帧已在 paddr 分支投递。
- dataSkip 密钥后无条件清空会丢帧；已删除该丢弃逻辑。
- join prepare 失败改走 handleNewState(SCAN)；cleanup 加 joinLock；
  cleanupPending 只看固件 vdev/peer 状态；新增 vdevStartIssued/
  peerCreateIssued 处理回复超时残留。
- 面板空列表复现：WCL Scan Results(0)。恢复 201 缓存，在
  finishWCLScan() 清 scanPending 前重发完整缓存（持久对象内存，避免
  IOMalloc UAF）。部署备份 `20261129-170725`。

## 列表再次为空与 CE3 污染（2026-11-29 17:25）

- 复现：连接 2F 后 DHCP 失败，随后面板其他网络消失。
  `ath10k-scan-bss-count=0`、`scan-feed-status=uncertain-previous`、
  `wcl-scan-reqs=57`、`scan-rounds=9`。
- 根因：join/cleanup 的某条 WMI 命令提交后 CE3 消费等待超时，
  `wmiTxOwned=true/wmiTxConsumed=false`；后续 START_SCAN 被
  `wmiSubmitCommand()` 的 `uncertain-previous` 永久拦截。
- 修复：uncertain 分支先读 CE3 `currentSrcRead`，若已追上
  `wmiTxNext` 则恢复 consumed/owned，并新增
  `ath10k-ce3-stale-recoveries`。部署备份 `20261129-172507`。
- 同版本保留 WCL 201 缓存在 ScanDone 前重发。

## 关联后“其他网络”为空（2026-11-29 17:29）

- 复现：自动连上 2F（RUN、key-installed=2）后，面板只剩当前网络。
- 日志：WCL Scan Results 5/8，但 `publishWCLBeacon` 的条件是
  `scanPending || joinPending || ic_state==SCAN || bssid==joinBSSID`；
  关联后后台扫描完成时 scanPending 已清，非当前 BSSID 全被丢弃。
- 修复：beacon 事件无条件 `publishWCLBeacon`（保留 201 缓存在
  ScanDone 前重发）。部署备份 `20261129-172944`。

## 第二次打开菜单列表为空（2026-11-29 17:35）

- 第一次打开后 WCL 缓存有结果；第二次打开触发新扫描，WCL 立即清空
  列表，而 HAL/WCL 扫描需要数秒，期间显示空。
- 修复：beginWCLScan 不再清 wclBeaconCache，并在 scanPending 置位后
  立即把上一次缓存重新 post 给 WCL；扫描完成后再由 finish 重发新缓存。
  部署备份 `20261129-173533`。

## 扫描实时喂帧（2026-11-29 17:43）

- 根因：`stageScanFrame()` 把 beacon 暂存到整轮扫描结束，才由
  `runScanCompletion()->feedStagedScanFrames()` 一次性喂 net80211/WCL。
  第二次打开菜单时 WCL 已清空列表，而扫描要 5s，期间必然空。
- 修复：`runWMIScan()` 每攒够 8 个暂存帧就调用
  `feedStagedScanFrames()`，WCL 边扫边收到 201；扫描结束再补一次。
  部署备份 `20261129-174323`。

## 扫描结果逐条实时上报（2026-11-29 17:50）

- 之前 scanStage 暂存，8 帧或整轮结束才 feed；第二次打开菜单
  在扫描完成前必然空。
- 改为 stageScanFrame 在 SCAN 态且非递归时**每收到一个
  beacon/probe response 就立即 feedScanFrameTo80211()**，
  net80211 建节点后立刻触发 WCL 201；不再依赖 8 帧阈值。
  仅递归/非扫描态仍暂存。部署备份 `20261129-174954`。

## RX 上下文直接 feed 导致空列表（2026-11-29 17:57）

- 逐条在 `stageScanFrame()`（RX 泵上下文）直接调用
  `feedScanFrameTo80211()->ieee80211_input()`，WCL 列表完全为空；
  说明 WCL/IO80211 postMessage 不能在 RX 上下文直接调用。
- 回退该分支；改在扫描 worker 的 `runWMIScan()` 中每有 1 个暂存帧
  就 `feedStagedScanFrames()`（workloop/thread_call 上下文），
  仍是逐条实时，但不在 RX 上下文碰 WCL。
- 同时移除 2F preferred，避免 auto-join 占用 join 状态。
  部署备份 `20261129-175749`。

## 扫描耗时分析（2026-11-29 18:00）

- airportd live scan 实测 1.58~2.5s，驱动 `scan-wait-ms=911`，
  但 HAL 收集窗口 5000ms、成功后冷却 `kScanGapTicks=10s`。
  菜单在冷却期打开时 WCL 要等下一轮，表现为“刷新很久”。
- 调整：kScanGapTicks 10→2，kWmiScanCollectMs 5000→3000，
  kWmiScanDrainMs 300→200。部署备份 `20261129-180009`。

## 静态 IP 测试与 TID 修复（2026-11-29 18:11）

- 静态 192.168.0.66/24 ping 192.168.0.1：ARP incomplete，
  `data-tx-failed=39`、`firmware-crash=1`、`join-status=ce4-busy`。
  说明 TX 数据帧仍被固件判非法，不是 DHCP 客户端问题。
- 参考 Ath10kMac::txPriorityTID：WMM 已协商且 portAuthorized 时
  数据必须用 QoS TID（DHCP 为 BE => 0），不能固定 16。
  已改为 `(portAuthorized && negotiatedWmmValid) ? 0 : 16`。
  部署备份 `20261129-181128`。
- 静态 IP 已清除，Wi-Fi 服务恢复 DHCP。

## WCL 扫描请求被 Unsupported 拒绝（2026-11-29 18:17）

- 真机 dmesg：`APPLE80211_IOC_WCL_SCAN_REQ` 返回 `0xe00002d5`
  （kIOReturnUnsupported），WCL `SCAN_MANAGER_EVENT_SCAN_REQ_FAILED`，
  面板无网络。
- 根因：beginWCLScan 对 channel subset 做严格校验，关联后 WCL 用当前
  BSS 信道（ch12/13 等）请求后台扫描，驱动侧该信道未标记 usable，
  直接返回 Unsupported，WCL 不再重试。
- 修复：channel subset 不可用时回退为全信道扫描（channelCount=0），
  不再拒绝请求。部署备份 `20261129-181716`。

## 二次复查：RUN 扫描 Busy 与 mbuf 截断（2026-11-29 18:29）

- 纠错：`0xe00002d5` 是 kIOReturnBusy，不是 Unsupported。关联后
  `beginWCLScan` 走 `ieee80211_begin_cache_bgscan()`，但本驱动没有
  安装 `ic_bgscan_start`，`F_BGSCAN` 永远不置位，于是无条件
  return Busy，WCL 面板清空。
  修复：RUN 态不再要求 F_BGSCAN，直接作为普通扫描；HAL
  `runScanWork` 允许 S_RUN，`runScanCompletion` 在 RUN 也发
  SCAN_DONE（不走 end_scan）。
- 数据面 P0：`sendMbuf/stashMbuf` 用 `mbuf_len()+mtod` 只拷贝 mbuf
  首段，链式 DHCP 帧被截断。改为 `mbuf_pkthdr_len()+mbuf_copydata()`。
- 每连接复位 `portAuthorized/keyPairInstalled/keyGroupInstalled/
  negotiatedWmmValid/dataSkip/rxDefer`，避免第二次连接提前 0x42、
  跳过 PEER_AUTHORIZE(1)。
- 部署备份 `20261129-182918`。

## RUN 扫描再次修正（2026-11-29 18:37）

- 复查确认 0xe00002d5 = kIOReturnBusy；关联后 `ieee80211_begin_cache_bgscan`
  因未安装 ic_bgscan_start，F_BGSCAN 永远为 0，WCL 扫描必失败。
- 修复：RUN 态不再调用 begin_cache_bgscan，也不检查 F_BGSCAN；
  HAL 允许 S_RUN 扫描，runScanCompletion 在 RUN 发 SCAN_DONE。
  部署备份 `20261129-183719`。

## TX 队列串行锁（2026-11-29 19:01）

- 结构性风险修复（下一步优先级 #3 的剩余项）：`serviceMgmtQueue()/
  serviceDataQueue()` 会从三个上下文并发进入——BSD `ath_start`、CE1 泵
  `handleHTTMessage`(0x07)、txCall `runTxService`；此前只有
  `txWorkRunning` 保护 txCall 自身，两个入口同时看到 `httTxOwned=false`
  即各自 submit → CE4 双提交（ce4-busy/描述符互踩）。
- 实现：新增可睡眠 `IOLock *txQueueLock`（ce4Submit 内有 IOSleep，不能用
  自旋锁）；两个队列函数改为外层 try-lock + 内层 `*Locked` 实现；拿不到
  锁的一方 `scheduleTxService()` 2ms 后由 txCall 补泵，绝不阻塞任何上下文。
  锁在 attach 分配、releaseAll 释放（txCall cancel 之后）。
- 新诊断属性：`ath10k-tx-lock-skips`（try-lock 失败转异步的次数，
  同时可作为新版本已加载的判据）。
- 无锁序风险：持锁路径（submitMgmtFrame/submitDataFrame/ce4Submit）不
  回调队列函数也不取 joinLock；持锁时长上界 ~100ms（kMgmtTxCeTimeoutMs）。
- 构建通过（BUILD SUCCEEDED，产物 18:59）；`make check-refs` 通过。
- 已 stage 到 `build/stage-ref-20261129-190146` 并切换 `stage-latest`；
  root 部署被本机安全策略拦截，待用户执行
  `./scripts/deploy-refport.sh`（或 sudo wrapper）后重启验证。

## 部署脚本修复：磁盘编号再次交换 + 报错吞字节（2026-11-29 19:15）

- 用户执行 `./scripts/deploy-refport.sh` 报
  `airportath10k-deploy-impl.sh: line 180: INFO_CONTENT?: unbound variable`。
- 根因一（真实失败）：磁盘编号第三次交换——Windows 盘现为 disk0
  （disk0s1 = Microsoft Reserved），OpenCore EFI 在 **disk1s1**（ESP）；
  root wrapper 硬编码 `--disk disk0s1` 已失效。
- 根因二（表象 bug，掩盖真实报错）：脚本 fail 消息里 `$INFO_CONTENT）`
  变量名后紧跟全角标点，bash（sh 模式）把多字节 `）` 吞进变量名，
  报 unbound variable 而不是打印真实消息。
- 修复：
  - `scripts/deploy-efi.sh` 及 wrapper/refport/load-kext/latest/v2-static
    共 13 处 `$VAR全角标点` 全部改为 `${VAR}全角标点`；
  - `scripts/airportath10k-deploy-wrapper.sh` 不再硬编码 disk0s1，改为
    扫描所有 EFI 分区、临时挂载只读探测 `EFI/OC/OpenCore.efi +
    config.plist`、卸载后取唯一命中者；多个命中则报错拒绝盲选。
- 验证：`sh -n` 通过；对 disk0s1 dry-run 现在正确报
  `disk0s1 不是 EFI 分区（Content=Microsoft Reserved）`。
- root 侧 impl/wrapper 仍是旧版，需用户重跑
  `sudo sh scripts/install-deploy-sudoers.sh` 更新后再
  `./scripts/deploy-refport.sh`。

## TX 串行锁真机验证 + DHCP 根因定位（2026-11-29 19:20）

- 用户已重新安装 root 侧脚本并部署 stage 190146 后重启。
- 新版本确认加载：`ath10k-tx-lock-skips` 属性存在（值 0，无锁竞争）。
- TX 串行锁效果：`data-tx-submitted=50`、`failed=0`（上一轮 42）、
  `firmware-crash=0`、无 ce4-busy；WPA2 全通（RUN/stage7/key2/无 deauth）。
- **DHCP 根因定位（rxSniff 实测）**：AP 的 DHCP Offer/ARP **已到达驱动**
  （192.168.0.1 广播 UDP/ARP，rx-sniff0/1/2）。帧结构为
  「24 字节 802.11 头 + 1 字节 IV 残留（ca/da/0a）+ 完整 SNAP」，
  且 fc1 Protected 位仍置位（0x42）；对照 EAPOL msg1（fc1=02、SNAP 干净
  无残留）——差异即 GTK 广播解密 vs PTK 单播。
- 机理：`ieee80211_input_hwdecrypt` 对 Protected=1 按「IV 完整」再剥
  8 字节，把 SNAP 一起吃掉 → decap 垃圾 → DHCP Offer 进不了 BSD。
- 修复（M1d138，`deliverRx80211FrameNow`）：
  1. 修 `protectedBit` 读位 bug：Protected 在 fc1（frame[1] bit6），
     此前误读 fc0 & 0x40（QoS subtype 位），rx-protected 恒 0；
     丢弃分支对 EAPOL 豁免（msg3 加密帧须走 net80211 软件解密）；
  2. 已解密数据帧归一化：SNAP 错位 1 字节 → 左移剥掉 IV 残留并清
     Protected 位（hwdecrypt 走「硬件已剥 IV」分支）；SNAP 就位只清位。
     新计数 `ath10k-rx-decap-fixups`。
- 构建通过（19:19）；已 stage `stage-ref-20261129-192015`；
  待用户 `./scripts/deploy-refport.sh`（root 侧 wrapper 已是自动识别
  disk1s1 的新版）并重启验证 `ipconfig getifaddr en4`。

## 19:36 复测：归一化生效，但 RXPROT 缺失仍拦住数据面（M1d139）

- 用户部署 192015 并重启、连接 2F 成功：RUN/stage7/key2/无 deauth/无崩溃。
- `rx-decap-fixups=4`——M1d138 归一化**生效**：本轮固件交付格式是
  「24 字节头 + SNAP 就位 + Protected 位残留」（无 1 字节 IV 残留；
  sniff3 有一例 1 字节残留 `1a`，两种分支都覆盖）。
- 但 DHCP 仍失败：`rx-bsd-input=0`、`is_rx_decap=0`。
- 根因（net80211 计数 + ni_flags 实证）：
  `is_rx_nowep=1`、`dup=1`、`ath10k-eapol-rx-ni-flags=0x26482`
  ——**NODE_RXPROT(0x8) 未置位**。input.c:587 的解密分支要求
  `RSNON && NODE_RXPROT`，缺失时所有带 HWDEC 标志的已解密帧进
  input.c:609 `is_rx_nowep` 丢弃。
- RXPROT 缺失来源：net80211 msg3 的 PTK 分支（pae_input.c:567-599）
  要求 `NODE_RSN_NEW_PTK`；本机 WCL join 时序下 msg1 到达时 supplicant
  仍在 INITIALIZE（net80211 丢弃 msg1），我们的 inline repair 补了
  supp 状态但 RSN_NEW_PTK 仍缺 → msg3 PTK 分支被跳过 → RXPROT 永不置位。
- 修复（M1d139）：`installKeyLocked` PTK 安装成功后补置
  `ni->ni_flags |= IEEE80211_NODE_RXPROT`（镜像 pae_input.c:599 语义：
  固件解密等价于"RX 保护已就绪"）。新增 `ath10k-bss-ni-flags` 属性。
- 构建通过（19:36），已 stage `stage-ref-20261129-193648`。
- 验收路径：连接后查 `ath10k-bss-ni-flags & 0x8` → `is_rx_decap>0` →
  `rx-bsd-input>0` → `ipconfig getifaddr en4` 返回 192.168.0.x。

## 21:45 复测：RXPROT 已生效，但 TX 复用触发固件崩溃（M1d139 真机结论）

- 用户部署 `stage-ref-20261129-214513` 并重启，连接 2F 成功：
  `net80211-state=4`、`join-stage=7`、`peer-mapped=1`、`key-installed=2`、
  `peer-authorized=1`、`mgmt-rx-deauth=0`。
- `ath10k-bss-ni-flags=148762 (0x2451a)`，已包含 `RXPROT(0x8)`；
  `rx-decap-fixups=12`，说明 M1d138 归一化与 M1d139 RXPROT 修补均生效。
- DHCP 仍失败，且数据面出现固件崩溃：
  `data-tx-submitted=41`、`data-tx-completed=8`、
  `data-tx-unconfirmed=33`、`data-tx-failed=1`、
  `data-tx-last-flags=66 (0x42)`、`data-tx-last-tid=0`、
  `data-tx-last-len=342`、`firmware-crash=1`、
  `fw-crash-value=0x00000003`、`tx-lock-skips=0`。
- 复核 `Ath10kMac` 与 refport 的 HTT TX 描述符：`0x42/0x46`、TID、
  frame length、TX id、fragment 地址、`0xffff` EXT_TXDESC 与 50 字节
  内联前缀逐字段一致，暂未发现描述符布局差异。
- 当前最可能的根因：refport 只有一份数据 Payload/Fragment/Command DMA，
  旧 watchdog 在 CE4 描述符消费后 400ms 即回收；但 CE4 消费不代表固件
  已完成 CCMP/重传，随后复用的 DMA 内容会破坏固件在途帧并触发断言。
  明文 `0x46` 不崩溃但 AP 丢弃，也符合加密路径耗时更长的特征。

## 数据 TX 多槽与完成事件驱动回收（M1d140，2026-11-29 22:28）

- 将数据 TX 改为 4 个独立 DMA 槽；每槽拥有 Payload、Fragment 和 HTT
  Command 缓冲，完成事件到达前不复用。
- HTT `0x07 TX_COMPL_IND` 按消息中的 TX id 查找数据槽，标记完成、释放
  `owned`、递减 pending，并更新成功/失败统计；管理帧 `0x0e` 仍走原状态。
- 数据队列增加槽满与 CE4 描述符未消费门禁；管理帧与数据帧共用 TX 串行锁。
- tx task 在管理帧或数据帧在途时补泵 CE1；取消普通数据帧 400ms 回收，
  仅管理帧保留 600ms 超时与重试逻辑。
- CE4 在 doorbell 后返回不确定失败时保留对应 DMA 槽，避免下一帧覆盖固件
  可能已读取的 Payload/Fragment/Command；管理帧重试与变体重发全部纳入
  `txQueueLock`，HTT 回调只登记延迟重试，不直接重入 CE4。
- 数据 pending 不再触发 2ms 自旋；超过 5s 无完成事件时记录
  `data-tx-completion-timeout`，请求回 SCAN，并在 PEER/VDEV 清理成功后
  重置数据槽，避免完成丢失造成永久停发。
- HTT `0x0e/0x07` 完成处理与管理帧 watchdog 均纳入 `txQueueLock`，
  避免超时清除旧帧时误清新帧 owned；所有重试仍在锁内提交。pending
  归零时 watchdog 同时清除停滞与恢复标志，迟到完成不会触发虚假 SCAN。
- 新增诊断：`ath10k-data-tx-slots`、`ath10k-data-tx-pending`、
  `ath10k-data-tx-owned-mask`、`ath10k-data-tx-complete-mask`、
  `ath10k-data-tx-oldest-ms`、`ath10k-data-tx-oldest-seen-ms`、
  `ath10k-data-tx-slot-drops`。
- 验证：`make check` 通过；`make check-refs` 通过；
  `AirportItlwm-Sequoia` Release/x86_64 构建通过。
- 构建产物：`build-ref/Build/Products/Release/Sequoia/AirportItlwm.kext`；
  可执行文件 SHA-256：
  `4e5d5c8bd66aa33d4e2e8e408dd1c5eb1f2308bae9c34e6e7f029b57efe38fcb`。
- 已本地 stage 为 `build/stage-ref-20261129-222807`；该候选尚未重启、
  尚未真机验证，后续重新构建与 EFI 部署见下节。验收重点：连接后
  `firmware-crash=0`、pending 能随完成事件回落、unconfirmed 不再增长、
  RX 进入 BSD，最终 `ipconfig getifaddr en4` 返回正常 DHCP 地址。

## M1d140 EFI 部署（2026-11-29 22:36）

- 用户明确授权写入 EFI 并等待手动重启；本次未执行重启。
- 重新执行 `AirportItlwm-Sequoia` Release/x86_64 构建，`make check` 与
  `make check-refs` 均通过；构建产物签名前 SHA-256 仍为
  `4e5d5c8bd66aa33d4e2e8e408dd1c5eb1f2308bae9c34e6e7f029b57efe38fcb`。
- 通过 `scripts/deploy-refport.sh` 部署
  `build/stage-ref-20261129-223540/Ath10kBootProbe.kext`；受限入口自动识别到
  本次内置 OpenCore EFI 为 `disk1s1`。磁盘编号可能互换，后续以含
  `EFI/OC/OpenCore.efi` 与 `config.plist` 的分区为判据。
- 旧 kext 与 config 已备份到 EFI 内
  `EFI/OC/AirportAth10k-Backups/20261129-223548/`；回滚时挂载正确 OpenCore
  EFI，从该目录恢复 `config.plist` 与 `Ath10kBootProbe.kext`。
- 部署脚本对 stage 执行 ad-hoc 签名；签名后 stage 与 EFI 中可执行文件
  SHA-256 均为
  `47518951a7d3b807f77b1dbf2df80e4bec5b4442daf64b47edbbfca7c9cd4c45`。
- `Kernel.Add[27]` 已启用 `Ath10kBootProbe.kext`，未报告已启用冲突项；
  kext/config 的 plist 校验与 `codesign --verify` 均通过，部署后 EFI 已卸载。
- 尚未重启、尚未确认新版本加载、尚未真机验证 DHCP 与数据 TX 稳定性。

## M1d140 重启后真机与 WCL SCAN panic（2026-11-29 22:57）

- 用户重启后确认加载 `io.github.airportath10k.AirportAth10kRef (2.4.0)`；
  WCL 自动关联 WPA2，曾观察到 `join-stage=7`、`peer-mapped=1`、
  `peer-authorized=1`、`key-installed=2`、`firmware-crash=0`。
- 多槽 TX 未再复现固件崩溃，但出现完成停滞：`data-tx-submitted=11`、
  `completed=4`、`failed=7`、`unconfirmed=0`，4 槽曾同时 owned，
  `oldest-seen-ms=6951`；随后按设计回到 SCAN，pending/owned/unconfirmed
  归零。恢复后 WCL 未自动重新关联，`en4` 无 DHCP 且 media inactive。
- RX 归一化仍生效（`rx-decap-fixups=2`），`rx-delivered=20`，但
  `rx-bsd-input=0`；同轮 `netstat -I en4` 的 Ipkts 非零，说明该属性不能
  单独作为“帧未进入 BSD”的判据。RX 数据面仍需结合 sniff/抓包定位。
- 22:51:45 生成 `/Library/Logs/DiagnosticReports/Kernel-2026-11-29-225145.panic`：
  `IO80211PostOffice::sendMail` 报 `corrupt list`，调用栈为
  `IOTimerEventSource::timeoutSignaled` →
  `AirportItlwmSkywalkInterface::finishWCLScan(int)` →
  `IO80211PostOffice::sendMail`。当前启动时间仍为 22:51:34，未部署新候选。
- 已暂停实验构建/部署，优先定位扫描完成定时器、WCL request 与 PostOffice
  通知的所有权；在根因修复前不再次部署同类 SCAN 恢复路径。
- `ath10k-diag prepare` 因 `sudo -n` 需要密码而未执行；免 sudo 运行时工具
  找不到 `Ath10kPciDevice`，实际暴露诊断属性的服务为 `AirportItlwm`。
- 安全约束回归：现有 `ath10k-rx-eapol-*` 属性包含原始 EAPOL 帧内容，违反
  “不得在日志/属性/文档中写入 EAPOL 内容”的项目规则；后续修复必须移除
  原始帧或改为不含帧内容的计数/摘要。

## WCL PostOffice 串行化与扫描代次修复（M1d141，2026-11-29）

- 定位到 SCAN panic 的上下文违规：`scanSource` 定时器在 IO80211 workloop
  线程上直接调用 `finishWCLScan -> postMessage -> sendMail`。项目现有 country
  通知路径已明确要求 PostOffice 调用持有命令门且不能位于 workloop 线程；
  扫描完成、JOIN 中止和停止路径没有遵守同一约束，并可并发访问扫描状态。
- WCL 消息改为 FIFO 批量投递：入队前复制 payload，由独立 `thread_call` 持有
  `_fCommandGate` 后统一发送，不在 workloop 线程进入 PostOffice；批量顺序保留
  `ScanResult -> ScanDone`、`LinkStatus -> FirstBeacon` 的消息次序。该路径同时
  消除 `publishWCLBeacon` 投递后立即释放 metadata 的所有权隐患。
- 扫描完成、超时和停止清理统一经过命令门；20 秒定时器增加绝对截止时间检查，
  旧定时回调不会提前结束新请求。`ic_wcl_scan_seq` 仅在请求被接受时递增，
  HAL 的普通完成、watchdog 和快速完成均携带代次，WCL 丢弃陈旧 `SCAN_DONE`。
- 删除 EAPOL 帧、SNonce/ANonce、PSK/PMK 前缀和原始 RX 片段的属性与 backing
  storage；仅保留计数、长度、消息编号、状态和标志。连接所需密钥处理未改。
- 验证：`make check` 通过，`make check-refs` 通过，
  `AirportItlwm-Sequoia` Release/x86_64 构建通过；产物为
  `build-ref/Build/Products/Release/Sequoia/AirportItlwm.kext`，可执行文件
  SHA-256：`75303e0fcb5a82ac476cdf33b3f5b3819dff0ba6060dd3aa1ecc341803414215`。
- 已按用户“写入EFI”授权部署：stage 为
  `build/stage-ref-20261129-234003/Ath10kBootProbe.kext`，暂存时可执行文件
  SHA-256 与上述构建一致；受限 root 入口通过 OpenCore 文件内容识别到
  `disk0s1`，更新 `Kernel.Add[27]` 后报告部署完成，未自动重启。
- 部署前的 ad-hoc 签名会改写 Mach-O 代码签名槽，签名后 stage 可执行文件
  SHA-256 为 `2cd88eb5a3fbd9a78e724cdc47560b050b6865948439b36c5fdc66a9305d2912`，
  `codesign --verify --deep --strict` 通过。EFI 中的旧 kext 和 config.plist 已备份至
  `EFI/OC/AirportAth10k-Backups/20261129-234009/`。
- 独立重挂载 EFI 复核被 `sudo` 规则阻止（仅允许受限部署入口，diskutil 需要
  密码）；因此 EFI 副本哈希、签名和配置仅依据部署脚本的输出与脚本内校验，
  尚未独立读回。部署完成后未自动重启，等待用户手动重启验证。

## M1d141 首次重启验证（2026-11-30 18:52）

- 用户回复 `1`，按项目约定继续真机验证；本次启动时间为 2026-11-30
  18:52:26。`kmutil showloaded` 确认加载
  `io.github.airportath10k.AirportAth10kRef (2.4.0)`，UUID 为
  `269EAF29-913E-30DF-AC1F-ACC880B985C6`；`system_profiler` 识别 en4 为
  QCA9377 Wi-Fi。版本号与 M1d140 相同，加载输出本身不能区分这两个候选。
- 本次启动后没有新增 Kernel panic 报告，近期内核日志未出现
  `finishWCLScan`、`sendMail` 或 `corrupt list`。原生底层扫描完成：
  `scan-status=complete`、`scan-completed=1`、`scan-bss-count=15`、
  `scan-done-events=8`；切换 en4 电源后仍未观察到 panic。
- 当前 `en4` 未关联、无 DHCP，`net80211-state=1`、`join-stage=0`、
  `peer-mapped=0`、`key-installed=0`，数据 TX/RX 计数均为 0。切换电源不会
  自动加入已保存网络，`wcl-join-requested=0`，尚未覆盖 WCL JOIN 路径。
- `sudo -n ./build/ath10k-diag prepare` 仍要求密码，且当前 `build/` 中没有
  `ath10k-diag` 可执行文件；继续通过原生 WCL 验证，不读取或记录 Wi-Fi 密码。
- 用户反馈系统 Wi-Fi 列表没有任何网络。CoreWLAN 直接调用
  `scanForNetworks(withName: nil)` 返回 `count=0`；同一轮 HAL 属性仍显示
  `scan-status=complete`、`scan-bss-count=14`、`scan-request-gen` 从 28 增至
  30、`scan-done-events` 从 27 增至 29。补充读取未带 `ath10k-` 前缀的 WCL
  属性后确认 `wcl-scan-reqs=48`、`wcl-scan-done-events=47`、
  `wcl-scan-pending-at-done=1`，说明 WCL 扫描请求与 HAL 完成事件均在递增；
  此前将 `ath10k-wcl-scan-requested=0` 当作 WCL 请求计数是误判。
- 当前 `scan-feed-ok=759`、`scan-feed-skipped=0`、`net80211-nodes=41`。
  当前候选二进制没有 `wcl-beacon-posts` 属性名字符串，因此不能以该属性缺失
  判断 Beacon 发布未执行；需在发布/FIFO 路径增加明确诊断后再区分。

## WCL FIFO 启动竞态修复（M1d142，2026-11-30）

- 源码复核发现 M1d141 的 `enqueueWCLMessage()` 在把首条消息链入 batch 前
  就调用 `thread_call_enter()`。工作线程可立即运行并释放空 batch，随后入队
  代码继续访问已释放的 `wclMessageBatch`，造成消息丢失或内核内存破坏；这与
  HAL/net80211 扫描正常、CoreWLAN 结果为空的现象一致。
- 修复为先完成消息入链，再启动新 batch 的 `thread_call`；批量投递的
  `postMessage` 末参数恢复为原生 WCL 路径长期使用的 `true`，不再依赖
  M1d141 中未确认的 `false` 生命周期假设。
- 验证：`make check` 通过，`make check-refs` 通过，
  `AirportItlwm-Sequoia` Release/x86_64 构建通过；产物为
  `build-ref/Build/Products/Release/Sequoia/AirportItlwm.kext`，架构检查为
  `Mach-O 64-bit kext bundle x86_64`，签名前可执行文件 SHA-256：
  `1235045f0bb7898162d788aa29f9e8f8bcb17ca8234b14936ee69b8f662a3dc4`。
- 已本地 stage 为 `build/stage-ref-20261130-194619/Ath10kBootProbe.kext`，
  ad-hoc 签名后的可执行文件 SHA-256：
  `cc19f4ff048452d72e0d2cef8aec38e075c37f16bec1e59f7bd293d2f5fa3f77`；
  `codesign --verify --deep --strict` 和 `plutil -lint` 均通过。
- 已通过受限 root 部署入口写入 `disk0s1` 的
  `EFI/OC/Kexts/Ath10kBootProbe.kext`，配置更新为 `Kernel.Add[27]`；覆盖前备份
  位于 `EFI/OC/AirportAth10k-Backups/20261130-200402/`。部署后 EFI 已卸载，
  未独立读回 EFI 副本哈希。当前尚未重启，M1d142 空列表与 panic 修复均待真机
  验证。

### M1d142 首次重启验证（2026-11-30）

- 系统于 2026-11-30 22:24:12 启动；`kmutil showloaded` 确认
  `io.github.airportath10k.AirportAth10kRef (2.4.0)` 已加载，UUID 为
  `64615F59-F440-3AA5-B6B8-1D6D54D387E8`。
- 本次启动后没有新增 Kernel panic；`/Library/Logs/DiagnosticReports` 中仍只有
  2026-11-29 的两份旧 panic 报告，近期日志未再出现 `finishWCLScan`、
  `sendMail` 或 `postMessage` panic。
- CoreWLAN 直接调用 `scanForNetworks(withName: nil)` 返回 `count=12`；
  `system_profiler SPAirPortDataType` 的 `Local Wi-Fi Networks` 同样显示 12 个
  网络。airportd 对应实时扫描日志记录 `scanResultsCount=16`、`inProgress=0`，
  说明 WCL 结果已进入系统扫描链路，M1d141 的空列表问题已修复。
- 扫描后 HAL/WCL 属性：`ath10k-scan-bss-count=15`、
  `ath10k-scan-done-events=54`、`wcl-scan-reqs=39`、`wcl-scan-done-events=97`、
  `ath10k-scan-feed-ok=1320`、`ath10k-scan-feed-skipped=0`、
  `ath10k-net80211-nodes=48`。
- `en4` 当前仍未关联、未取得 DHCP。旧 `build/ath10k-diag` 只匹配 BootProbe 的
  `Ath10kPciDevice` 服务，不能用于当前 `AirportItlwm` 正式驱动；关联与 WPA2
  需通过系统 Wi-Fi UI/CoreWLAN 触发后继续验证。


## Sequoia 生产构建纳入常规检查（2026-12-01）

- 工程复核确认正式生产产物来自 `refport/itlwm/itlwm.xcodeproj` 的
  `AirportItlwm-Sequoia` scheme；该目标编入 `Ath10kHal.cpp`，启用
  `AIRPORT_WCL`、`AIRPORT_ATH10K`、`IO80211FAMILY_V2` 与
  `__IO80211_TARGET=__MAC_15_2`，目标架构 x86_64、最低部署版本 15.2。
- 发现原 `make check` 没有构建这个实际生产目标，只构建 legacy kext、
  probe、bootprobe 与 V2 skeleton；因此以往 `make check` 通过不能单独证明
  Sequoia 生产 bundle 能编译。
- 新增 `make production-sequoia` / `make check-production`，
  并把 `check-production` 纳入完整 `make check`。新增构建脚本自动定位
  MacKernelSDK；仅在缺失项目内 SDK 路径时临时建立被忽略的符号链接，
  不覆盖已有 SDK、不改写参考目录。
- 新增 `check-sequoia-kext.sh`，验收 x86_64-only、bundle ID、
  NetworkController、QCA9377 PCI match 和 IO80211/IONetworking/Skywalk
  依赖，并输出可执行文件 SHA-256。
- 新增 `docs/PRODUCTION_BUILD.md`，更新 README 的生产路线与构建目标说明。
- 本次仅修改 `AirportAth10k/` 内的 Makefile、脚本与文档；没有修改
  `master`、外部参考仓库、EFI，也没有加载或部署 kext。当前执行环境未运行
  macOS/Xcode，故 Xcode 编译与 `make check-refs` 仍须在开发机验证；
  本次不得将其记为已通过。


## HTT explicit-PADDR RX 所有权保护（2026-12-01）

- 对照 Linux ath10k `htt_rx.c` 的 explicit-PADDR 路径，确认固件返回的 DMA
  地址不仅要落在 RX pool 范围内，还必须在 host 的 live-buffer ownership
  记录中仍属于 firmware；重复/陈旧地址必须拒绝。Linux 在处理完成前不立即
  复用 RX buffer，而由单独 refill task 按 ring fill level 分批补充。
- 新增生产 HAL 的 `RXBufferOwnership<1023>`：ring 未配置前 pool 归 host；
  成功提交 `HTT RX_RING_CFG` 后才转为 firmware-owned；每次 PADDR 完整批次
  先校验 ID 范围、owner 与批次内重复项，再原子转交给 host。
- `serviceOneRxPaddr()` 现在先同步 pool，再验证 DONE。DONE 未置位时保留
  host ownership，不投递、不回收。已移除 PADDR 路径对 in-order read index
  的推进；实验性 recycle 在 ring 和 index 两次 DMA sync 成功后才将 owner
  转回 firmware。
- 新增 ioreg 计数：firmware-owned / host-owned、ownership errors、not-DONE、
  recycled、recycle-failures。默认 `ath10k_rx_recycle=0` 保持不变。
- 新增 `tests/test_rx_ownership.cpp`，覆盖初始 owner、ring post、整批转移、
  stale/重复/越界拒绝、回收与 reset；已把测试纳入 host test target。
- 验证：独立 C++17 所有权状态机测试使用 Clang、`-Wall -Wextra -Werror`、
  AddressSanitizer 与 UndefinedBehaviorSanitizer 编译运行通过。完整仓库
  `make tests` / `make check`、Sequoia Xcode 构建、`make check-refs` 与
  真机 RX 尚未执行，不记录为通过。
- 限制：DONE 未就绪或 pool sync 失败的 buffer 会进入固定容量、按 ID 去重的
  pending FIFO，在后续 WMI pump 中重试；若 RX pump 退出则仍留在 host-owned，
  不会提前归还 DMA。当前 recycle 仍是逐 buffer append，不是 Linux 式 bounded
  batch refill；PADDR chained-buffer/A-MSDU 语义及独立 legacy RX_FRAG_IND handler 仍待实现。故不得
  启用 recycle 实验开关或据此宣称持续 RX 已通。
- 详细记录：[RX ownership review](RX_OWNERSHIP_2026-12-01.md)。

- 后续将 PADDR indication 内的 RX pool DMA 同步收敛为每批一次，避免同一批
  多 buffer 对整池重复执行 `syncFromDevice()`；同步失败时整批继续归 host，
  新增 `ath10k-rx-paddr-pool-sync-failures` 观测值。

- 新增 `RXPendingQueue<1023>`：pool sync failure 或 DONE 未就绪的 ID 进入
  固定容量 FIFO；按 ID 去重，后续 `wmiPumpOnceBody()` 在同一 pump owner 门内
  重试；ring 重新配置成功后清空旧 pending。新增 pending depth/high-water/retry/drop
  ioreg 计数，并扩展单测覆盖 FIFO、回绕、重复拒绝、容量边界和 clear。
- 重新执行独立 Clang C++17 状态机测试，`-Wall -Wextra -Werror`、
  AddressSanitizer、UndefinedBehaviorSanitizer 均通过。完整仓库测试和
  Sequoia Xcode 构建仍未运行。

## RX bounded refill 设计复核（2026-12-02）

- 复核生产 HAL 的 `serviceOneRxPaddr()`：实验性 recycle 仍对每个 buffer
  单独执行 ring DMA sync 和 index DMA sync；该路径仍默认关闭，不具备持续流量
  验收条件，禁止启用。
- 明确下一阶段必须分离「PADDR 返回但 DONE 未就绪」pending FIFO 与
  「CPU 已完成处理、等待重新投递」refill FIFO，且 refill 只能由现有串行
  WMI pump owner 执行。
- 新增 bounded refill 事务设计：每次最多 32 个 buffer；整批校验后写 ring，
  ring sync 一次、index sync 一次；两次同步均成功后才统一提交 FIFO、
  ownership 和软件 producer index。任何同步失败都不得提前把 buffer
  交还固件。
- 新增对应故障注入测试矩阵与真机验收门槛，详见
  [RX ownership review](RX_OWNERSHIP_2026-12-01.md)。
- 本次只提交文档，没有修改驱动执行路径，没有启用 recycle，没有部署 EFI。
  完整 `make check`、`make check-refs`、Sequoia Xcode build 和真机测试
  仍未执行；不能据此宣称 RX 回收已实现或数据面已打通。
 
## RX refill primitives and fault tests (2026-12-02)

- Added allocation-free `RXRefillQueue`: duplicate/capacity rejection, FIFO
  peek without dequeue, exact-prefix commit, clear/reset and membership checks.
- Added atomic `RXBufferOwnership::repostBatch` validation and commit.
- Added a bounded `publishRXRefillBatch` transaction primitive. It validates
  host ownership and duplicate IDs, writes a bounded producer batch, performs
  one ring sync and one index sync, and only then commits queue and ownership.
- Added fake-publisher tests for ring-sync failure, index-sync failure and retry,
  FIFO ordering, ring wrap, bounded batch sizes, duplicate enqueue, queue reset,
  and no premature ownership transfer.
- Reviewed the actual DMA wrapper: `syncForDevice()` is a thin wrapper around
  `IOMemoryDescriptor::synchronize(kIODirectionOut)` and exposes only success /
  failure. The source does not establish that a failed index synchronization
  guarantees the device cannot observe the staged index. Therefore the new
  transaction primitive is host-test infrastructure only; it is NOT wired into
  `Ath10kHal`, and RX recycle remains disabled. Production integration is
  blocked until this failure/visibility contract is proven or a quiesce/
  rollback protocol is designed.
- Tests have been added but have not been executed in this environment:
  GitHub Actions exposes no run for this commit, and this workspace cannot
  access the repository over the network. Do not report these tests as passing.


## RX index publication ambiguity quarantine (2026-12-02)

- 将 refill publisher 的索引同步结果从 bool 改为三态：
  `Published`、`NotVisible`、`Uncertain`。只有明确证明设备未看到
  staged producer index 的失败才允许重试。
- 对 `Uncertain` 结果，refill FIFO 进入 poisoned 状态：保留所有待处理 ID
  和 host ownership，拒绝后续 peek/enqueue/commit，直到确认 RX ring reset
  后才能 clear，避免固件可能已取得缓冲区而主机重复发布。
- 测试新增 ambiguous index-sync failure 隔离场景；原有 fake DMA
  `NotVisible` 场景仍覆盖安全重试。
- 当前 `Ath10kDMABuffer::syncForDevice()` 只是
  `IODMACommand::synchronize(kIODirectionOut)` 的 bool 包装，不能证明
  `NotVisible`。因此生产适配器若遇到同步失败必须映射为 `Uncertain`；
  该 helper 仍未接入 HAL，RX recycle 继续关闭。
- 本次没有在本环境运行测试或 Sequoia 构建；测试代码已补充，不代表已通过。

## HTT ring accounting / fragment indication audit (2026-12-02)

- 复核生产 HAL 的 RX ring：2048 个地址槽，初始投递 1023 个 buffer；
  producer index 初值为 1023，当前代码只写 index DMA page 的 word 0。
  word 1 仅作为诊断读取，尚未证明它是可用的 firmware consumer cursor。
- 因此不能臆造 consumer index/free-slot 公式；生产 refill 必须基于固件实际
  返回的 PADDR buffer，并维持 bounded fill-level，不能无条件填满 2048 槽。
  对照 Linux ath10k：refill 从共享 alloc_idx 继续追加，并明确限制 ring
  常驻填充量低于半环，避免 refill overrun。
- PADDR parser 保留了 f[9] bit 6 的 in-order frag 元数据。进一步对照
  Linux ath10k_htt_rx_in_ord_ind() 后确认：该位会被记录/诊断，但 Linux
  仍按普通 PADDR list + A-MSDU 路径处理，不应把它误判为“每个地址都是
  不完整 802.11 MPDU”。生产 HAL 现在只按每个地址项自身的 discard flag
  丢弃，保留 frag 元数据计数。
- 另行发现 HTT type 0x0a RX_FRAG_IND 是完全独立的 legacy 消息格式，
  Linux 有专用 buffer-pop/RAW/crypto/FCS handler。旧 HAL 将其误送进普通
  RX_IND range parser；现改为 fail-closed 计数丢弃，避免按错误布局解析。
  专用 handler 和隐式 ring buffer lifetime 尚未实现，因此仍不宣称支持该消息。
- 本轮只补充基于生产代码与 Linux ath10k 源码的审查结论，没有猜测性修改
  producer/consumer 算法，没有启用 RX recycle，也没有部署 EFI。测试与
  Sequoia 构建未在本环境执行。
- 后续：针对独立 legacy RX_FRAG_IND，先确认当前 QCA9377 固件是否会发送该
  消息及其 implicit-ring 消费语义；若确实使用，再实现专用 buffer-pop、RAW/
  crypto/FCS 处理并补齐 ownership 测试。PADDR 的 frag 元数据已按 Linux
  in-order 路径处理，不再把它当作整批丢弃条件。
- 新的 PADDR entry 对照确认每项是 paddr/u16 msdu_len/fw_desc/reserved，
  fw_desc bit0 才是 discard。Linux 还依赖 msdu_len、ring2_more_count 和
  LAST_MSDU 来处理长度、跨 buffer chaining 与 A-MSDU 分组；当前 HAL 尚未
  覆盖这些语义。下一步先审计 QCA9377 descriptor offsets，并设计保守的
  A-MSDU/chained-buffer处理或明确丢弃策略，再考虑 bounded refill 接入。

## HTT PADDR frag metadata parser and RX_FRAG_IND separation (2026-12-02)

- 新增纯逻辑 RXPaddrHeader/parser：校验 16-byte header、1..64 个地址项及
  完整 indication 长度，并显式保留 header byte 9 bit 6 fragment 标志。
- 生产 HAL 改用该 parser，不再单独读取 count；新增
  ath10k-rx-paddr-fragment-indications 元数据计数。
- 后续 Linux 源码对照纠正了 flag 解释：它是 in-order PADDR indication 的
  frag 元数据位，Linux 仍继续走正常 PADDR/A-MSDU 路径；生产 HAL 不再因
  该位丢弃整批 buffer，只按地址项自身 discard flag 决定是否交付。
- 独立 HTT type 0x0a RX_FRAG_IND 不是同一个标志。旧代码曾把它误送入
  RX_IND range parser；现改为专用 fail-closed 计数，新增
  ath10k-rx-frag-indications / ath10k-rx-frag-unsupported-drops。真正的
  implicit-ring buffer-pop、RAW/crypto/FCS 处理仍未实现。
- 单测新增 null/短 header、count 0/超上限、截断地址列表、普通 indication
  与 frag bit 解析场景。测试代码已写入，但当前环境未执行。
- RX recycle 仍关闭；ring accounting 和 DMA index visibility 门槛仍未解除。

- 本轮按 Linux `ath10k_htt_rx_pop_paddr32_list()` 核对 in-order PADDR：普通
  非 offload 路径以 entry 的 `msdu_len` 作为 descriptor 后的 payload 长度，
  而不是从 RX descriptor `msdu_start` 字段取长度。旧 HAL 使用 `buf + 24`
  作为交付长度来源并不符合该路径；现已改为解析每个 PADDR entry 的 LE16
  `msdu_len`，并把长度一起保存在 DONE retry 队列中，交付前按固定 buffer
  payload window 做边界检查。该修改尚未执行测试/编译。


## PADDR payload window bounds test seam (2026-12-02)

- 新增纯逻辑 `rxPayloadWindowValid()`，把 PADDR descriptor-stripped
  payload 长度与固定 DMA buffer window 的边界校验变为可独立测试的逻辑；
  生产 HAL 已改为调用该 helper。
- 新增最小长度、最大可用长度、超限、offset 越界和 buffer 短于 offset
  的单测。当前执行环境不能运行 macOS/Xcode 构建；该测试尚未执行。
- 未修改 RX descriptor layout、FCS/decap 语义或 A-MSDU 处理；RX recycle
  仍关闭，未部署 EFI。

- 同步将运行时 RX payload 指针改为引用 RX_RING_CFG 的
  `msdu_payload_offset`（75 × 4 = 300 bytes），并添加编译期断言；
  PADDR 与 legacy RX 路径不再各自硬编码 `buf + 300`。

- PADDR `info` 新增解析 offload bit（bit 5）；Linux ath10k 将 offload
  list 交给独立处理路径，当前 HAL 未实现，现对该 indication 的 entry
  fail-closed 丢弃并保留 ownership/DMA 同步流程。增加诊断计数和 flag
  parser 测试，尚未执行编译或测试。

- 将 PADDR offload 与 per-entry discard 的合并决策抽为纯逻辑 helper，
  生产 dispatch 与单测共用；新增覆盖两种 discard 来源及组合情况的测试。

- 修正 PADDR 诊断计数单位：in-order PADDR 列表的每个 descriptor 是 MSDU
  entry，不能直接等同 MPDU；将 `ath10k-rx-paddr-mpdus` 改为
  `ath10k-rx-paddr-msdus`，PADDR 路径不再误增通用 MPDU 计数。

- 对照 Linux ath10k 的 `ath10k_htt_rx_msdu()` 审查 FCS：RAW 需要裁掉
  4-byte FCS，Native Wi-Fi 不做通用裁剪，Ethernet-II 不应盲目减 4。
  当前 HAL 对 RAW/未知 mode fail-closed，只交付 Native Wi-Fi 和 Ethernet；
  删除 Ethernet input 中无效的 FCS 空判断，未擅自增加裁剪。固件实际
  mode/payload 仍需 QCA9377 真机 descriptor 验证。

- RX decap format审查：Linux `rx_desc.h` 明确区分 RAW(0)、Native Wi-Fi(1)、
  Ethernet-II/DIX(2)、802.3 SNAP/LLC(3)。新增共享枚举/提取 helper，PADDR
  路径显式交付 1/2，0/3 继续 fail-closed；新增 RAW 与 SNAP/LLC 独立丢弃计数。
  SNAP/LLC 含 DA/SA/length + RFC1042 LLC/SNAP，不能原样当 Ethernet-II 交给
  BSD `if_input`。新增四种格式映射单测（尚未执行）；固件实际 descriptor
  偏移、A-MSDU 分组和 SNAP/LLC 转换仍待真机/完整协议验证。

- 进一步对照 Linux `ath10k_htt_rx_extract_amsdu()` 确认普通 PADDR 的
  A-MSDU 分组依据是 RX descriptor `msdu_end.info0.LAST_MSDU`，每个
  indication 可能包含多个 A-MSDU；这与 monitor-mode chained buffer
  使用 PADDR entry `reserved/last_frag` 完全不同。当前 HAL 仍逐 entry
  独立 dispatch，聚合帧语义尚未闭环。下一步必须先精确定位 QCA9377
  `msdu_end.info0` descriptor offset，再做 group ownership/rollback；
  不允许据此贸然打开 recycle。

- QCA9377 RX descriptor offset进一步核实：Linux QCA9377 PCI hw params 使用
  `qca988x_rx_desc_ops` / legacy RX descriptor v1。项目 ring offset 表
  `msdu_end_offset=word 10`，`rx_msdu_end_common.info0` 在其后 +16 bytes，
  即 buffer byte 56（payload 从 byte 300 开始）。新增常量与编译期范围检查。
- 新增 FIRST_MSDU(bit14)/LAST_MSDU(bit15) 纯解析和测试。A-MSDU 多 entry
  重组未实现前，PADDR 中非 standalone entry 不再单独交付，新增
  `ath10k-rx-paddr-non-standalone-drops` 计数；保留函数公共尾部，避免未来
  recycle 路径因提前 return 被绕过。测试尚未执行，RX recycle 仍关闭。


## Bounded RX A-MSDU grouping primitive (2026-12-02)

- 新增无动态分配的 `RXAMSDUGroup<MaxMembers>`，保存有序 buffer ID 与
  `msdu_len`；支持 standalone、跨 PADDR indication 的 FIRST/continuation/LAST
  分组，以及一个 indication 中连续出现的多个分组。
- 对缺少 FIRST 的 continuation、嵌套 FIRST、重复 buffer ID、容量溢出统一
  fail-closed，并清空部分成员，避免把不完整前缀误交付。完成组由调用方显式
  clear 后才能接收下一组；ring reset/异常恢复也可清除未完成组。
- 新增单测覆盖 standalone、跨 indication、连续多组、异常边界、重复 ID、
  容量溢出和 reset。
- 该 helper 目前仅是纯元数据状态机，尚未接入生产 PADDR dispatch。它要求
  每个成员先通过 pool DMA sync 和 descriptor DONE 检查；生产接入前仍需实现
  group-wide pending/retry、整组 ownership/rollback，并确认 Native Wi-Fi
  与 Ethernet-II 两种 decap 的 macOS 交付契约。任何成员未就绪时整组不得
  部分交付或回收。RX recycle 继续关闭；本环境未运行测试或构建。


## A-MSDU delivery contract review (2026-12-02)

- 对照 Linux ath10k 与 mac80211 发现：Linux 并非把普通 in-order A-MSDU
  成员拼成一个伪造的 802.11 帧，而是按顺序逐个提交 MSDU；除最后一个外，
  每个成员带 `RX_FLAG_AMSDU_MORE`，后续成员还带
  `RX_FLAG_ALLOW_SAME_PN`，让 mac80211 正确处理共享 MPDU sequence/PN
  的重复与重放检查。
- 当前 macOS HAL 对每个 Native Wi-Fi 帧调用普通 net80211 输入路径，
  尚未确认 IO80211/net80211 是否存在等价的 A-MSDU 子帧元数据接口。
  因此不能仅凭 Linux 行为就把每个 Native Wi-Fi 成员作为普通独立帧提交；
  这可能触发 duplicate sequence 或 replay 误判。
- Ethernet-II decap 的每个 entry 本身是独立 Ethernet frame，最终可逐条走
  BSD input；但必须先等完整 group 的全部成员就绪并校验成功，避免前半组
  已交付、后半组异常的部分交付。
- A-MSDU accumulator 已扩展保存每个成员的 decap format、buffer ID 与长度。
  Native Wi-Fi A-MSDU 交付仍保持阻断，待确认 macOS API contract 或实现
  经验证的适配；不得在未确认固件 payload layout 前拼接伪造 802.11 frame。


## A-MSDU accumulator hard化与接收栈契约 (2026-12-02)

- 强化 `RXAMSDUGroup`：拒绝零长度成员；同一聚合组必须使用一致的
  decap format；格式不一致时整组清空。已增加相应测试。
- itlwm 使用的 OpenBSD 派生 net80211 接收路径通过 MPDU QoS 头中的
  A-MSDU-present bit 判断聚合帧，并由 `ieee80211_amsdu_decap()` 解析
  一个完整 mbuf 中串行排列的子帧；它没有 Linux mac80211 那种逐 MSDU
  `RX_FLAG_AMSDU_MORE` / `RX_FLAG_ALLOW_SAME_PN` 旁带元数据契约。
- 因此，当前 `deliverRx80211Frame()` 不能把固件拆分出的 Native Wi-Fi
  A-MSDU 成员当成普通独立 802.11 帧提交；也不能在未证明每个 PADDR
  成员的 header/payload 布局、原始 QoS/sequence/security 元数据可保留前
  直接拼接。Native Wi-Fi 非 standalone 成员继续 fail-closed。
- 现有 PADDR worker 对 DONE 成员立即处理，对未 DONE 成员单独放入
  `RXPendingQueue` 延后重试。这会导致后续已就绪 entry 越过较早的 pending
  entry。生产接入分组前，必须先改成统一的、有序 per-buffer work queue
  或等价的序列事务队列；只有整组成员均 DONE、DMA 同步、验证和 ownership
  检查全部完成后才允许交付。当前 helper 本身没有解决生产顺序问题。
- Ethernet-II 成员仍可考虑在完整 group 验证后逐条 BSD input。本次没有
  开启生产分组或 RX recycle。


## 有序 PADDR work queue 基础设施（2026-12-02）

- 新增无动态分配的 `RXOrderedQueue<BufferCount>`，作为生产接入前的状态机基础。
  与旧的“只保存未就绪项”的 retry queue 不同，新队列支持整批原子入队；
  容量不足、重复 ID 或批内重复时不会只入队一部分。
- 仅提供非破坏性队首 peek 和精确 `commitHead(expected)`。队首 descriptor
  未就绪时可以重复 peek，但不能提交后续 entry；提交校验 ID/status/length。
- 单测增加 FIFO、队首阻塞、错误队首提交拒绝、空队列、环形回绕、批内重复、
  容量溢出和 reset 覆盖。
- 本次只新增 helper 和测试，尚未接入 `Ath10kHal`；生产路径仍有立即处理与
  pending retry 分流问题。下一步必须先完成整批预检/原子入队，再改变 ownership，
  worker 只处理队首。固件已归还但因队列容量/校验失败无法入队的 buffer，必须
  保持 host-owned 并隔离，不能丢失 ID 或提前回收。
- 当前环境未执行单测或 Sequoia 生产构建。RX recycle 继续关闭，Native Wi-Fi
  A-MSDU 继续 fail-closed。


## PADDR 生产路径接入有序队列（2026-12-02）

- 生产 HAL 已将 retry-only 的 `RXPendingQueue` 替换为
  `RXOrderedQueue`。每条通过解析的 PADDR indication 先形成有界 work batch，
  在 ownership 变化前完成队列预检，再整批转为 host-owned 并按 indication
  原始顺序入队。
- 删除 ready entry 直接处理的 fast path。最初已 DONE 与尚未 DONE 的成员
  全部经过同一队列和 worker。worker 同步 pool 后只 peek 队首；只有精确的
  ID/status/length 项处理完成后才 commit。队首未 DONE 或 ownership 不一致时
  保留原位并阻塞所有后续成员，等待下一次 RX pump 或 ring reset。
- 队列预检/容量异常时 fail-closed：有效返回批次转为 host-owned 后隔离，
  不部分交付；预检后出现不应发生的入队失败也保留 host ownership。
- RX recycle 仍关闭。未来若启用 recycle，repost 失败时保留 host ownership，
  不会因重试而重复向网络栈交付同一帧。
- 本次建立的是 PADDR entry 顺序，不代表 A-MSDU 整组验证/交付已实现；
  Native Wi-Fi non-standalone 仍丢弃。单测、构建和真机验证尚未执行。


## RX recycle opt-in closed (2026-12-02)

- Production audit found the experimental `ath10k_rx_recycle=1` boot argument
  could still activate the legacy per-buffer repost code. That path cannot
  establish whether a failed producer-index DMA sync was visible to firmware.
- The boot argument is now ignored and the runtime recycle flag is forced off,
  covering both explicit-PADDR and legacy RX paths. This is a safety guard,
  not a refill implementation; ownership remains host-side after processing.
- Re-enable remains blocked on a proven index-visibility/quiesce contract,
  bounded production refill integration, and reset recovery. No local build,
  host tests, or hardware test has been run for this change.


## PADDR diagnostic accounting (2026-12-02)

- 修正 `rxPaddrMsdus` 计数位置：现在在合法 PADDR header 解析后按 indication 条目数累加，
  不再在 worker 每次处理/重试队首时递增。队首因 descriptor DONE 尚未可见而多次重试，
  不会再虚增 MSDU 计数。
- 该变更只修正诊断计数，不改变队列、DMA 同步、ownership 或数据交付行为；尚未执行本机编译。


## RX ring reset / DMA sync safety audit (2026-12-02)

- 检查 `Ath10kDMABuffer::syncFromDevice()/syncForDevice()` 与仓库内的
  `IODMACommand.h` 契约：`synchronize(kIODirectionIn/Out)` 只说明在原始
  IOMemoryDescriptor 与 DMA command/bounce buffer 之间同步数据；API没有承诺
  失败时“设备一定未观察到写入”，也没有提供 firmware DMA quiesce/barrier。
  因此返回 bool 不能用于推导可安全回滚的 producer index。RX pool sync 失败
  继续保留队列和 host ownership；RX recycle 继续禁用。
- 复核 `repostHttRxRing()` 的调用点：它只由 VDEV_UP 后的实验分支触发，代码已有
  M1d43 固件 assertion 观测记录；该路径会重写整环、重置索引并再次提交
  RX_RING_CFG，不能把“命令提交成功”误当成固件已静默旧 DMA 的证明。
- 已忽略 `ath10k_rxcfg_on_up=1`，并在用户尝试启用时输出提示；默认保留 VDEV_UP
  前配置的 RX ring，不再允许 boot-arg 重走已知触发 assertion 的实验路径。
- 这是一项安全熔断，不是 reset/recovery 实现。真正恢复仍需先证明固件停止
  DMA/旧 ring 不再被访问，再完成新 ring 配置和 ownership generation 切换。
  本次未执行本机编译或硬件验证。

## HTT RX_RING_CFG one-shot submission guard (2026-12-02)

- 复核 runHTTRxSetup() 生命周期：当前仅在 bring-up 阶段调用，但函数本身没有防止重复调用；成功提交 RX_RING_CFG 后会清空 ordered queue 并重置 firmware-posted ownership。若未来某条恢复/重试路径再次调用，提交命令不等于旧固件 DMA 已停止，清空队列会丢失仍由主机隔离的 buffer 记录。
- 增加 one-shot latch：RX_RING_CFG 提交前先把 setup stage 锁定为 2；即使 httSubmitCommand() 返回失败，也按结果可能不确定处理，拒绝再次重写/发布 RX ring。后续调用返回 htt-ringcfg-already-attempted，不清队列、不重置 ownership。
- 仅在启动初始化 stage 尚未到达 2 时允许首次配置；这不是 DMA quiesce 或 recovery 实现。真正恢复仍需有明确固件停止 DMA 的证据及 ownership generation 切换。
- 本次未执行本机编译、单测或真机验证；RX recycle 继续关闭。

## HTT RX slot-ID allocation fail-closed guard (2026-12-02)

- 审查 `runHTTRxSetup()` 发现 `httRxIds` 分配失败时原代码仍继续发送 HTT VERSION_REQ / RX_RING_CFG，最终可能向固件发布 RX ring，却没有主机侧 slot→buffer ID 映射；后续 PADDR indication 会因 `!httRxIds` 被丢弃，且启动状态容易误报为 RX ready。
- 现在在任何 HTT 命令提交前检查 `httRxIds` 分配结果；失败设置 `htt-rx-id-allocation` 并中止初始化，不向固件发布 RX ring。
- 本次仅增加 fail-closed 检查，不改变成功路径。未执行本机编译、单测或硬件验证；等到 RX bring-up 关键里程碑再安排用户统一测试。

## HTT RX slot-ID table teardown (2026-12-02)

- `httRxIds` 通过 `IONew(UInt16, kHTTRingEntries)` 分配，但原 `releaseAll()` 未释放该表；重复 attach/detach 或初始化失败后清理会泄漏该分配。
- `releaseAll()` 在取消并等待 TX/join worker 后，使用匹配的 `IODelete` 释放 ID 表并置空，再释放 DMA buffers。该表仅用于 host slot→pool ID bookkeeping，不改变固件 DMA ownership 结论。
- 未执行本机编译或硬件验证；下一个 RX bring-up 里程碑再集中请用户测试。


## Scan-worker detach timeout guard (2026-12-02)

- 复核 detach() 的 worker 生命周期时发现：扫描 worker 等待循环虽有 5 秒上限，`scanWorkRunning` 超时后却没有像 RX pump 一样中止 detach；流程仍会继续 ifdetach() 与 releaseAll()，存在 worker 仍访问 WMI/CE/DMA 或 net80211 状态时释放资源的风险。
- 增加超时 fail-closed 分支：若扫描 worker 在等待窗口后仍运行，detach() 直接返回，不执行 ifdetach()、DMA 释放或 BAR unmap。该行为可能暂时保留资源，但优先避免 use-after-free。
- 该保护只覆盖 host scan worker 生命周期，不代表固件 DMA 已停止。当前尚未找到可据以证明 firmware 已 quiesce 的 teardown handshake；在确认设备级停止/复位语义前，不应把 cancel/wait host worker 当成固件 DMA barrier。
- 本次未执行本机编译、单测或真机验证。


## Detach worker ordering and firmware DMA teardown audit (2026-12-02)

- 在 net80211 `ifdetach()` 之前增加 TX 与 join worker 的 `thread_call_cancel_wait()` / free；两类 worker 入口均检查 `shuttingDown`，避免协议栈拆除期间仍读取 `ic`、WMI 或 CE 状态。资源释放阶段保留原有空指针检查，因此不会重复释放 thread_call。
- 对照 Linux `drivers/net/wireless/ath/ath10k/pci.c` 的 `ath10k_pci_hif_stop()`：其明确指出配置 HTT RX ring 后，阻止设备继续访问 host memory 的必要步骤是先 reset chip，再执行 buffer cleanup。更精确地说，QCA9377 的 `pci_soft_reset` 为 NULL，`pci_hard_reset` 绑定到 `ath10k_pci_qca6174_chip_reset()`，该路径执行 cold reset、等待 target-init，再执行 warm reset。
- 本项目已有 `warmResetTarget()`，复用了相近的 SI0 → CPU reset → CE reset → target-init 序列，但当前 `detach()` 尚未调用它；`releaseAll()` 仍会直接释放 HTT pool/ring/index 与 CE rings。仅停止 host worker 并不能证明 firmware 已停止 DMA。
- 暂不把现有 warm-reset 函数直接塞入 detach：它会重新初始化 CE pipes 并等待 target-init，需先明确 reset 成功/失败时的状态、CE pipe teardown 顺序、host interrupt 屏蔽与失败时保留 DMA 的完整事务边界。贸然调用可能在 reset 不完整或 CE 仍引用 ring 时释放内存。
- 下一步应实现独立的 teardown quiesce 事务：停止并同步 host workers/interrupts，执行 QCA9377 对应的芯片 soft reset，确认 reset 状态后禁用并读回 CE pipes；任一步失败都不释放 DMA/BAR 资源。此项是释放 DMA 前的关键安全门槛。
- 本轮没有执行本机编译、单测或真机验证。


## Target DMA quiesce before detach (2026-12-02)

- 在所有 host worker（bring-up、RX、scan、TX、join）均已停止后，detach 现在检查 target 是否可能持有 host DMA ring：`cePipesProgrammed || httSetupStage >= 2`。
- 若没有 target-owned DMA ring，沿用普通 SOC_WAKE 收尾；若存在，先恢复 host PCIe ASPM，再读取 `SOC_GLOBAL_RESET` 并置位 `kSocGlobalResetMask`，等待 `kColdResetDelayMs`（20 ms），随后不再访问 target MMIO，也不 deassert reset。
- Linux ath10k `pci.c` 的 cold-reset 注释明确说明 `SOC_GLOBAL_RESET` 将 Target（包括 PCIe）置于 RESET，且复位后 PCIe 访问需等待 20 ms；其 HIF stop 路径也明确要求先 reset chip，才能清理可能被 HTT RX ring 引用的 host buffers。QCA9377 upstream reset 路径使用 QCA6174 chip-reset 序列（cold + warm），本实现仅复用其 cold-reset 的“置入 reset”阶段，并为卸载场景保持 reset，不尝试重新启动 firmware。
- 若 BAR0 不可用、reset 寄存器不可读或 reset 写入失败，detach 直接中止，不执行 `ifdetach()`、`releaseAll()` 或 BAR unmap，保留 DMA memory，避免设备仍访问已释放内存。
- 成功路径中 `releaseTargetWake()` 会因 reset helper 清除 `wakeAsserted` 而跳过 MMIO；`releaseAll()` 随后只释放 host allocations 并解除 BAR 映射，不再对 target CE registers 做 deinit/readback。
- 这是基于 upstream reset 语义建立的 teardown 安全门槛，尚未在 QCA9377 真机验证“保持 SOC_GLOBAL_RESET 期间 macOS PCI BAR unmap/资源释放”的行为。仍需在关键里程碑由用户执行编译与真机 detach/reattach 测试；本轮未执行本机编译或硬件测试。


## Partial CE programming teardown coverage (2026-12-02)

- 进一步审查 `initCopyEnginePipes()` 发现，`cePipesProgrammed` 仅在所有 CE 初始化成功后才置 true；若中途失败且 `deinitCopyEnginePipes()` 回滚也失败，已有 CE 可能仍引用 DMA ring，但原 teardown guard 会漏判。
- 新增 `cePipesMayBeActive`：开始 CE 初始化尝试前即置 true；只有全部 CE deinit/readback 成功，或 teardown 全局复位成功后才清除。detach guard 现在同时检查 `cePipesMayBeActive`、`cePipesProgrammed` 和 `httSetupStage >= 2`。
- `releaseCERings()` 不擅自清除不确定状态；只有 quiesce 或完整 deinit 成功才清除该标志，避免单纯释放 host ring 后掩盖 target 仍可能持有 DMA 地址的事实。
- 本轮未执行本机编译、单测或真机验证。

## 2026-12-04 continuation: production RX A-MSDU source review

- Re-opened the active `agent/sequoia-production-consolidation` branch and
  verified the Sequoia production HAL source rather than relying on the older
  progress snapshot.
- Confirmed that normal in-order PADDR handling now uses a serialized ordered
  work queue, whole-indication ownership preflight, a shared pool DMA sync,
  DONE-gated head processing, and bounded A-MSDU member accumulation.
- Confirmed Ethernet-II A-MSDU delivery validates and copies every member
  before calling BSD `if_input()`; malformed/incomplete groups are dropped
  as a whole. Native-Wi-Fi A-MSDU, RAW, SNAP/LLC, fragment and offload paths
  remain fail-closed.
- RX recycle remains disabled by default. The opt-in refill path has a bounded
  batch publisher and an explicit uncertain-index-sync quarantine, but it is
  not production-validated and must not be enabled.
- Updated `docs/RX_OWNERSHIP_2026-12-01.md` to supersede stale statements that
  A-MSDU grouping is wholly unimplemented and to record the remaining hardware
  and test gates.
- Documentation-only commit: `b0f2f6f1a36301a8d9992fecb821e16d8354cff5`.
- No CI workflow run was associated with this documentation commit. Host
  `make tests`, `make check`, `make check-refs`, Sequoia Release build and
  physical-device RX remain unverified in this execution.
- Next: audit reset/stop/deauth paths for ordered-queue and partial A-MSDU
  invalidation; add targeted host tests for group context/indication boundary
  behavior; then request one local validation milestone.

### 2026-12-04 RX lifecycle hardening

- Found that an incomplete PADDR A-MSDU could remain in the accumulator when
  net80211 transitioned back to SCAN, allowing stale members to survive into
  a later association attempt.
- Added a deferred reset handoff: SCAN callbacks set
  `rxAmsduResetPending` under `wmiPumpStateLock`; the serialized WMI/RX pump
  consumes it and discards the partial group before retrying queued PADDR work.
  The RX-owned accumulator is never mutated directly by the callback thread.
- Initialized the handoff flag with the HAL state. Updated the RX ownership
  review with the race-avoidance rationale and validation boundary.
- Code commits: `8e5faea233926a1cc4e68bd71fe63c1a978847db`,
  `946910cef28b2a6bd5d90c4384837333aaf49724`,
  `84b698637b8fdfb893ffe29b128af8c6070dacf0`.
  Documentation commit: `118881dd3ff8bfb4f69ff0a50a20958e9756cd84`.
- Validation remains pending: no macOS/Xcode environment is available through
  this GitHub editing session; do not treat source review as a passing build or
  hardware test.


## 2026-12-04 reference-project boundary clarification

- 明确外部 `Ath10kMac/` 与 `itlwm/` 是只读参考项目，不作为 AirportAth10k 的构建目标；不要求构建它们，也不要求其文档、GitHub workflow、issue template 等非构建文件存在。
- 区分项目内受版本管理的 `refport/itlwm/` 移植工作区与工作区根目录下的外部 `itlwm/` 参考副本，避免将两者混淆。
- `make check-refs` 保留为可选的手动完整性审计，不属于 `make check`、构建、测试、CI 或提交门禁。审计发现差异只作提示，不再以非零状态阻断流程；不得为了消除提示而自动重生成参考快照。
- `make check` 的驱动自身构建、ABI 检查和宿主机测试仍保持原样。legacy IO80211 include 默认改为项目内 `refport/itlwm/include`，不再依赖外部 `../itlwm/include`；Sequoia 生产目标使用项目内 `refport/itlwm`。
- MacKernelSDK 的 headers/libkmod 是独立 SDK 构建输入（当前默认路径位于 `../Ath10kMac/MacKernelSDK`），不是 Ath10kMac 驱动源码或其构建产物；构建只检查所需 SDK 文件，不构建 Ath10kMac 项目本身。
- 本次为协作规范、Makefile 帮助说明、可选审计脚本及进度文档的边界澄清；尚未执行本机构建或测试。

## 2026-12-04 RX A-MSDU indication-boundary protocol cross-check

- 对照 Linux ath10k htt_rx.c 的 in-order PADDR 路径复核 indication 边界：
  ath10k_htt_rx_in_ord_ind() 将单个 indication 的 PADDR 条目组成有序 list，
  ath10k_htt_rx_extract_amsdu() 只在遇到 LAST_MSDU 时结束当前组；若
  indication list 耗尽仍没有 LAST，返回 -EAGAIN，调用方将该 indication
  视为异常并清理剩余 list。一个 indication 可以包含多个完整 A-MSDU。
- 因此本项目生产路径在 indication 最后一项仍处于 Pending 时丢弃未完成组，
  不把 A-MSDU 跨 indication 拼接，是 fail-closed 的边界处理；此前纯
  RXAMSDUGroup helper 支持跨调用累积只是通用状态机能力，不代表生产路径
  允许跨 indication。生产队列的 lastInIndication 标记承担这一层约束。
- 参考源码：
  https://kernel.googlesource.com/pub/scm/linux/kernel/git/davem/net-next/+/69973b830859bc6529a7a0468ba0d80ee5117826/drivers/net/wireless/ath/ath10k/htt_rx.c
  （ath10k_htt_rx_extract_amsdu() 与 ath10k_htt_rx_in_ord_ind()）。
- 本次为协议语义复核与进度记录，没有改变 RX 行为；Native-Wi-Fi A-MSDU
  仍 fail-closed，RX recycle 仍关闭。未执行本机编译、单测或硬件验证。

## 2026-12-04 HTT data TX completion count hardening

- 复核 CE1/HTT 完成事件路径后，确认数据 TX 在途槽容量固定为
  `kDataTxSlots = 4`，每个 `TX_COMPL_IND` 的完成 ID 数量不可能超过本地
  同时在途的数据描述符数。
- 原解析仅检查 count 非零和消息字节数足够；现在增加 `count <=
  kDataTxSlots` 上限，拒绝不可能的完成条目数，避免异常 indication 触发
  无意义的大循环。畸形计数在 `txQueueLock` 内更新 mismatch 统计并退出，
  不触碰任何 TX slot/DMA 所有权。
- 正常完成仍逐 ID 精确匹配 owned slot；只有匹配成功才清除该 slot 的
  owned 并递减 pending。重复、过期或未知 ID 只计 mismatch，不会释放其他
  slot。管理帧与数据帧共用 TX ID 分配器，仍只在完成事件确认后允许复用。
- 修改文件：`refport/itlwm/itlwm/hal_ath10k/Ath10kHal.cpp`。
  本轮未改变 DMA 回收策略；未执行本机编译、单测或硬件验证。


## 2026-12-07 data TX deterministic-submit retry preservation

- Audited the data TX handoff from `if_snd` / the bounded EAPOL-priority
  staging queue into `submitDataFrame()`. The caller removed the packet from
  its source queue and freed the mbuf before submission. Several deterministic
  failures before the CE4 doorbell (target-awake check, buffer allocation or
  DMA-span validation, TX-ID exhaustion, DMA sync, and a CE4 busy/preflight
  rejection) returned false without preserving the Ethernet frame.
- Added a bounded retry handoff into the existing `dataSkip` staging ring for
  those deterministic failures, and schedule another TX service pass. The
  handoff also covers a transient connection-cleanup gate or a temporarily
  unavailable data slot.
- Kept the important ownership distinction: once `ce4Submit()` marks the
  doorbell outcome uncertain, the frame is not replayed because firmware may
  already have observed the command; its TX slot and DMA buffers remain pinned
  for the matching completion or a confirmed target reset. Invalid input and
  retry-ring overflow remain explicit drops with counters.
- Deferred EAPOL frames are inserted at the staging-ring head and explicitly
  retried ahead of ordinary data held during the RSN handshake; ordinary
  deferred frames retain tail ordering. The staging ring is mutated only from
  the existing `txQueueLock`-serialized submission path. This change does not
  alter CE4 descriptor ownership or completion matching.
- Code commits:
  `827e4bc37a4e6f983638726c79ed777c0d5dc906`,
  `c0534061c39d39e0ff2deb324cb7d6e29d730551`,
  `80471871f0cdf14057da7db5311f1b76677495fc`,
  `8e3e961457c1df79a1f2342680a5172c9c1305cd`,
  `7e46ccef62fec827e42640ab2f50226abb26d55d`.
- Source review only: no local compile, host tests, Sequoia build, or hardware
  validation has been run for this change. The retry path remains bounded and
  must be covered by the next host-test/build milestone.


## 2026-12-07 management TX deterministic-submit retry preservation

- Continued the same dequeue-to-submit audit for `ic_mgtq`. The management
  caller releases the dequeued mbuf and its node reference after the bounded
  synchronous submit attempts. If all attempts failed before CE4 doorbell
  ownership became uncertain, the original management frame otherwise had no
  remaining retry image.
- After the three immediate attempts, the submit wrapper now copies a
  deterministically rejected frame into the existing bounded
  `mgmtRetryBuffer`, marks the asynchronous retry pending, and schedules the
  existing delayed TX worker. This uses the same retry budget and completion
  handling already used for management completion failures.
- The guard explicitly requires `!httTxOwned`; uncertain doorbell outcomes
  remain pinned and are never replayed. A frame is not cached when shutting
  down or when it cannot fit the retry buffer.
- Code commit: `2338d0970f9d3a54c568a2f5efcf8be06f2cda37`.
- Source review only; no local build, host tests, Sequoia build, or hardware
  validation has been run.


## 2026-12-07 management retry-buffer serialization

- Follow-up review found two association retry paths that bypassed
  `serviceMgmtQueueLocked()`: the scan-tick association-IE variant sender and
  the TX-worker association-timeout sender. Either could attempt a newer
  management frame while `mgmtRetryPending` owned the only retry image, and
  `submitMgmtFrameOnce()` previously cleared that pending flag on entry.
- Both association retry paths now defer while a management retry is pending.
  The shared submit boundary also rejects a non-retry source while the retry
  image is pending, and the synchronous wrapper will not overwrite an already
  pending retry image after a rejected attempt.
- The pending-state checks are performed while holding `txQueueLock`; an
  initial unlocked worker predicate is only a scheduling hint and no longer
  reads `mgmtRetryPending`. This keeps the retry-buffer ownership decision
  serialized with management TX submission.
- Code commits:
  `555b3fcdab31b7ca3de59fbbd42a3d456b7bd82e`,
  `3f609565ffa279737900d3de469fef47879a13b7`,
  `b9bc354a7921e311cca17807b147da0d552c1393`.
- Source review only; no local build, host tests, Sequoia build, or hardware
  validation has been run.


## 2026-12-07 data TX retry budget and completion-status semantics

- Rechecked the data `TX_COMPL_IND` status field against Linux ath10k
  `htt.h` / `htt_rx.c`: status values distinguish OK, DISCARD, NO_ACK,
  and POSTPONE (the latter is documented for high-latency operation).
  Linux maps NO_ACK separately from DISCARD; a nonzero status therefore does
  not prove that firmware never transmitted the frame. In particular, blindly
  replaying NO_ACK at the Ethernet layer could duplicate traffic.
- Kept completion-status failures diagnostic-only for now. The existing
  per-status histogram and last-status fields are retained; no completion
  failure is automatically replayed until QCA9377 firmware-specific semantics
  are validated on hardware.
- Found a separate retry-loop issue in the deterministic pre-doorbell
  preservation added earlier: a permanently failing condition could cycle a
  frame through the bounded staging ring indefinitely. Added a per-entry retry
  count to `dataSkip`, preserved it across EAPOL-priority and ordinary dequeue
  paths, and capped deterministic submit retries at two additional attempts.
  Fresh frames staged during the RSN handshake start with a zero retry count.
  Exhaustion is an explicit `dataTxDropped` event with
  `data-tx-retry-limit`; uncertain doorbell outcomes remain non-replayable.
- Code commits:
  `7f8e6994401727af26870fe470f8ca0785fc698e`,
  `29e532d505bad2efd095f1e4afe6e64abdb3e24b`.
- Source review only: no local compile, host tests, Sequoia build, or hardware
  validation has been run for these changes.


## 2026-12-07 TX worker scheduling vs teardown serialization

- Audited every `txCall` access in the production HAL. Previously
  `scheduleTxService()` read and entered the raw `txCall` pointer without
  synchronization, while detach/releaseAll could concurrently
  `cancel_wait`, free, and null that handle. The TX watchdog also entered the
  handle directly, bypassing the scheduler.
- Scheduling now takes `stateQueueLock`, checks `shuttingDown`, and enters
  the delayed call only while the handle is protected by that lock. The
  watchdog routes through the same scheduler; no direct `thread_call_enter`
  of `txCall` remains.
- Added `cancelTxService()`: it removes/nulls the handle under
  `stateQueueLock`, then performs `thread_call_cancel_wait/free` outside the
  spin lock. Both detach and `releaseAll()` use this helper. This closes the
  stale-handle scheduling/free race without waiting while holding the lock
  needed by producers.
- Lock-order review of all scheduler call sites found them outside
  `stateQueueLock`; several intentionally call the scheduler while holding
  `txQueueLock`. Teardown does not hold `stateQueueLock` while waiting for
  the worker, so this change does not introduce a reverse lock-order wait.
- Code commits:
  `4a3e5912c1d87805ac3adc9405abf352c2589eaa`,
  `b8e48c2945d9a14fe2f7d92feb328fb18865d626`.
- Static source review only; no local compile, host tests, Sequoia build, or
  hardware validation has been run for this change.


### Follow-up: explicit TX worker execution serialization

- Extended the teardown review to the worker's own running guard. The previous
  `txWorkRunning` check/set/clear was not protected by a lock, so it was not
  a reliable concurrency guard if a second invocation overlapped the first.
- `txWorkRunning` and the new `txWorkRerunPending` are now protected by
  `stateQueueLock`. An overlapping entry coalesces into one rerun; worker exit
  clears the running flag and schedules that rerun after releasing the spin
  lock. The missing-`txQueueLock` exit path also clears the running flag and
  preserves a pending rerun.
- Attach initializes both fields. The scheduler/cancellation lock remains
  separate from the sleep-capable TX queue lock; no spin lock is held while
  pumping CE events, submitting frames, servicing queues, or waiting for a
  thread call.
- Follow-up code commits:
  `ed1a2d95e113cde0078de993685926f4ffa9f8a7`,
  `8f8bc464dc0b8437bd9dbe92a15cdb79ad6cbe77`.
- Static review only; compilation and runtime validation remain pending.

## 2026-12-07 data TX slot teardown and completion-lock audit

- Followed the four-slot data TX lifecycle from allocation and submit through
  TX_COMPL_IND, watchdog retention, detach quiesce, and releaseAll().
  Slot ownership remains serialized by txQueueLock; a completion releases
  only an exact matching owned ID, while an uncertain CE4 doorbell retains
  the slot and DMA until completion or confirmed target reset. The watchdog
  reports stalled ownership but does not time-release DMA.
- Found a resource-lifecycle omission: management TX buffers and the lazily
  allocated per-slot data TX payload/fragment/command buffers were not
  explicitly released by releaseAll(). Added idempotent releases for all
  TX DMA buffers and reset the host slot bookkeeping after workers have been
  stopped and target DMA has been quiesced. This prevents allocations leaking
  across detach/reattach.
- Hardened TX_COMPL_IND against a missing txQueueLock: because data slot
  submit is impossible without that lock, the event now returns without
  touching completion counters or ownership state rather than using an
  unsynchronized fallback.
- Code commit: `bb19c730e5f619517b4fd1c239a21f6d842b61c7`.
- Static source review only. No local compile, host tests, Sequoia build, or
  hardware validation has been run for this change.

### Follow-up: keep TX worker guard through final queue servicing

- A second pass over runTxService() found that the running flag was cleared
  before its final serviceMgmtQueue()/serviceDataQueue() calls. A concurrent
  callback could therefore enter a new worker body while the previous callback
  was still servicing/submitting queues, despite the explicit execution guard.
- Moved the running-flag clear and rerun snapshot to the true end of the worker.
  Entries during final queue servicing now set the coalesced rerun flag, and
  only one worker body can own the complete service interval.
- Code commit: `6ca7c8c2875f1408f1cc911acae0650fd301c029`.
- Static review only; local build and runtime validation remain pending.
