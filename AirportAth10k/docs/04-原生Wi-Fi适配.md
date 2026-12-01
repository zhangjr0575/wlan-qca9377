# 04 原生 Wi-Fi 适配

本文回答三个问题：

1. macOS 原生 Wi-Fi 驱动到底要实现哪些接口？
2. QCA9377 的 WMI/HTT 模型如何映射到这些接口？
3. Sequoia 15.2+ 的 Skywalk/WCL 路径怎么落地？

---

## 1. 版本矩阵与接口选择

| macOS | 控制器基类 | 接口基类 | 关键宏 | provider |
| --- | --- | --- | --- | --- |
| 10.14–13 | `IO80211Controller` | `IO80211Interface` | `__IO80211_TARGET=__MAC_10_x` | `IOPCIDevice` |
| 14.0–14.3 | `IO80211Controller` | `IO80211Interface` | `__IO80211_TARGET=__MAC_14_0` | `IOPCIDevice` |
| 14.4–15.1 | `IO80211Controller` | `IO80211SkywalkInterface` + `IO80211InfraProtocol` | `__IO80211_TARGET=__MAC_14_4` | `IOPCIEDeviceWrapper` |
| 15.2+ | `IO80211ControllerV2` | `IO80211InfraProtocol` + WCL | `AIRPORT_WCL`, `IO80211FAMILY_V2`, `__IO80211_TARGET=__MAC_15_2` | `IOPCIEDeviceWrapper` |
| 26 | `IO80211ControllerV2` | 新 WCL/AVC | `AIRPORT_WCL`, `__IO80211_TARGET=__MAC_26_x` | `IOPCIEDeviceWrapper` |

**本项目 v1 目标**：15.2+（Sequoia）。建议保留 legacy 构建用于早期 bring-up 和单元回归，但产品目标只发布 V2/WCL 构建。

> 不要试图用一个二进制同时覆盖 14.x 与 15.x。`apple80211_*` 结构体、`IO80211InfraProtocol` 虚表、WCL 消息布局都可能不同。使用独立 target + 独立 Info.plist，按 `__IO80211_TARGET` 编译。
>
> 命名提示：`Airport/IO80211ControllerV2.h` 里的类名仍然是 `IO80211Controller`（通过 `IO80211FAMILY_V2` 切换头文件族），不是 `IO80211ControllerV2`。本文用「V2 控制器」指代这套 ABI，代码里仍写 `class AirportAth10k : public IO80211Controller`。

---

## 2. 类层次与职责

### 2.1 Legacy 路径（14 / 15.1）

```text
IO80211Controller
 └─ AirportAth10k
      ├─ probe/start/stop
      ├─ createInterface() -> AirportAth10kInterface : IO80211Interface
      ├─ apple80211Request(type, req, interface, data)
      ├─ getHardwareAddress / setHardwareAddress
      ├─ enable/disable
      ├─ setLinkStatus
      └─ stopDMA / hardwareOutputQueueDepth / performCountryCodeOperation / enableFeature
```

最小实现集合：

- `apple80211Request`：所有 `SIOCGA80211`/`SIOCSA80211` 的分发。
- `stopDMA`：停止 TX/RX DMA。
- `hardwareOutputQueueDepth`：返回 TX 队列深度（例如 256）。
- `performCountryCodeOperation`：国家码重置/设置。
- `enableFeature`：至少支持 `kIO80211Feature80211n`。
- `createInterface`/`configureInterface`：创建并初始化 `IO80211Interface`。
- `getHardwareAddress`：返回固件 MAC。

### 2.2 Skywalk 路径（14.4+）

```text
IOPCIDevice
 └─ IOPCIEDeviceWrapper : IOService
      └─ AirportAth10k : IO80211Controller(V2)
           ├─ createInterface() -> AirportAth10kEthernetInterface : IOEthernetInterface
           │    └─ 伪装 provider 为 IO80211SkywalkInterface（避免 Skywalk cast panic）
           ├─ fNetIf : AirportAth10kSkywalkInterface : IO80211InfraProtocol
           └─ apple80211SkywalkRequest / apple80211VirtualRequest
```

- `IOPCIEDeviceWrapper` 持有真正的 `IOPCIDevice`，负责 MSI、电源、workqueue；`AirportAth10k` 匹配 wrapper 而不是 PCI 设备。
- `AirportAth10kEthernetInterface` 的 `getProvider()` 在 attach 后返回 Skywalk interface，这是 itlwm 的 workaround，必须保留。
- `AirportAth10kSkywalkInterface` 需要实现 `IO80211InfraProtocol` 的纯虚函数。itlwm 的做法：核心 40 多个实现，其余在头文件里返回 `kIOReturnUnsupported`。

### 2.3 WCL 路径（15.2+）

`itlwm/AirportItlwm/WCL/` 是当前唯一可参考的完整实现。它包含：

- `WCL.hpp`：消息号、结构体、偏移 `static_assert`、扫描/关联/密钥的编解码辅助。
- `WCL.cpp`：`AirportItlwmSkywalkInterface` 的 WCL 扩展方法（扫描、关联、断开、密钥、链路、国家码、BSS 信息、流量计数）。
- `Sequoia-Info.plist`：`NetworkController` + `itlwm` 两个 personality。

本项目应把它拆成：

```text
src/airport/wcl/
├── WclProtocol.hpp     # 纯协议：消息号/结构体/编解码/静态断言
├── WclAdapter.hpp/.cpp # 把 WCL 请求翻译成 Ath10kDriver 调用
├── WclEvents.hpp/.cpp  # 把驱动事件翻译成 WCL 消息
└── WclStubs.hpp        # 未实现方法的 unsupported 兜底（按版本分支）
```

**原则**：WCL 层不直接碰 WMI/CE；只调用 `Ath10kDriver` 门面。这样即使 WCL ABI 变化，也只改这一层。

---

## 3. `apple80211` ioctl 语义与实现清单

### 3.1 分发骨架

```cpp
SInt32 AirportAth10k::apple80211Request(unsigned int type, int req,
                                        IO80211Interface *interface, void *data)
{
    switch (req) {
    case APPLE80211_IOC_STATE:       return getSTATE((apple80211_state_data*)data);
    case APPLE80211_IOC_POWER:       return getPOWER((apple80211_power_data*)data);
    case APPLE80211_IOC_SSID:        return getSSID((apple80211_ssid_data*)data);
    case APPLE80211_IOC_BSSID:       return getBSSID((apple80211_bssid_data*)data);
    case APPLE80211_IOC_CHANNEL:     return getCHANNEL((apple80211_channel_data*)data);
    case APPLE80211_IOC_RSSI:        return getRSSI((apple80211_rssi_data*)data);
    case APPLE80211_IOC_NOISE:       return getNOISE((apple80211_noise_data*)data);
    case APPLE80211_IOC_SCAN_RESULT: return getSCAN_RESULT((apple80211_scan_result**)data);
    case APPLE80211_IOC_SUPPORTED_CHANNELS: return getSUPPORTED_CHANNELS((apple80211_sup_channel_data*)data);
    case APPLE80211_IOC_CARD_CAPABILITIES:  return getCARD_CAPABILITIES((apple80211_capability_data*)data);
    case APPLE80211_IOC_PHY_MODE:    return getPHY_MODE((apple80211_phymode_data*)data);
    case APPLE80211_IOC_OP_MODE:     return getOP_MODE((apple80211_opmode_data*)data);
    case APPLE80211_IOC_LINK_CHANGED_EVENT_DATA: return getLINK_CHANGED_EVENT_DATA(...);
    case APPLE80211_IOC_SCAN_REQ:    return setSCAN_REQ((apple80211_scan_data*)data);
    case APPLE80211_IOC_ASSOCIATE:   return setASSOCIATE((apple80211_assoc_data*)data);
    case APPLE80211_IOC_DISASSOCIATE:return setDISASSOCIATE();
    case APPLE80211_IOC_CIPHER_KEY:  return setCIPHER_KEY((apple80211_key*)data);
    case APPLE80211_IOC_RSN_IE:      return setRSN_IE((apple80211_rsn_ie_data*)data);
    case APPLE80211_IOC_POWER:       return setPOWER((apple80211_power_data*)data);
    default: return kIOReturnUnsupported;
    }
}
```

`type` 是 `SIOCGA80211`/`SIOCSA80211`；不要只按 `req` 分发，因为部分 ioctl 同时有 get/set。

### 3.2 必须实现的 ioctl（v1）

| ioctl | 方向 | 数据来源 | 备注 |
| --- | --- | --- | --- |
| `STATE` | get | `LinkState` | `APPLE80211_STATE_DISCONNECTED/SCANNING/ASSOCIATING/CONNECTED` |
| `POWER` | get/set | `powerOn` 标志 | set 触发 `enable/disable`；不要在 set 里做长阻塞 |
| `SSID` | get | `JoinedBss.ssid` | 未连接返回 `6`（itlwm 约定） |
| `BSSID` | get | `JoinedBss.bssid` | 未连接返回错误 |
| `CHANNEL` | get | `LinkInfo.channel` | 带 `APPLE80211_C_FLAG_*` |
| `RSSI` | get | `LinkInfo.rssi` | dBm；未连接返回 `0` 或错误 |
| `NOISE` | get | `LinkInfo.noise` | 可先用固定 `-95` |
| `SCAN_RESULT` | get | `ScanCache` 迭代 | 无更多返回 `5`/`12` |
| `SUPPORTED_CHANNELS` | get | `ChannelPlan` | flags 按版本裁剪 |
| `CARD_CAPABILITIES` | get | 固定能力位 | 不要宣告 WPA3/PMF |
| `PHY_MODE` | get | 2.4/5G + HT/VHT | |
| `OP_MODE` | get | STA | |
| `LINK_CHANGED_EVENT_DATA` | get | `LinkEvent` | |
| `SCAN_REQ` | set | 启动扫描 | 支持 SSID/信道过滤 |
| `ASSOCIATE` | set | `JoinRequest` | 返回成功≠已连接 |
| `DISASSOCIATE` | set | 断开 | 异步；等状态回调 |
| `CIPHER_KEY` | set | `KeyRequest` | PTK/GTK |
| `RSN_IE` | set | 保存覆盖 | assoc 帧使用 |
| `COUNTRY_CODE` | get/set | 监管策略 | 可先部分支持 |
| `RATE` / `RATE_SET` / `MCS` / `VHT_MCS_INDEX_SET` | get | 固件统计/协商结果 | UI 显示速率 |
| `DEAUTH` | get | 最近 deauth 原因 | |
| `ASSOCIATION_STATUS` | get | 关联状态/原因 | |
| `DRIVER_VERSION` / `HARDWARE_VERSION` | get | 版本字符串 | |

### 3.3 `getSCAN_RESULT` 的返回值约定

itlwm 的实现（`AirportSTAIOCTL.cpp:1394`）：

```cpp
if (fNextNodeToSend == nullptr) {
    if (fScanResultWrapping) {
        fScanResultWrapping = false;
        return 5;          // 迭代结束
    }
    fNextNodeToSend = first;
    if (!fNextNodeToSend) return 12;  // 无结果
}
... fill result ...
fNextNodeToSend = next;
if (!fNextNodeToSend) fScanResultWrapping = true;
return kIOReturnSuccess;
```

**不要**返回 `kIOReturnNoMoreData` 或 `kIOReturnNotFound`；airportd 不认。新项目用同样的 5/12 约定，并在 `ScanCache` 层做稳定快照（扫描期间不修改正在迭代的列表）。

### 3.4 `SCAN_RESULT` 的通道 flags

Ventura+ 只接受有限 flags，否则 Wi-Fi 列表不刷新（`AirportSTAIOCTL.cpp:330-340`）：

```cpp
ret |= APPLE80211_C_FLAG_2GHZ | APPLE80211_C_FLAG_5GHZ;
ret |= APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ;
```

新项目按 `__IO80211_TARGET` 分支：14.x 可带 DFS/40/80，15.x 先只带基础 flags，确认列表刷新后再逐步加。

### 3.5 `apple80211_key` 的 ABI

`AirportSTAIOCTL.cpp:255-330` 有 `static_assert`：

```cpp
static_assert(__offsetof(struct apple80211_key, key_ea) == 92);
static_assert(__offsetof(struct apple80211_key, key_rsc_len) == 80);
static_assert(__offsetof(struct apple80211_key, wowl_kck_len) == 100);
static_assert(__offsetof(struct apple80211_key, wowl_kek_len) == 120);
static_assert(__offsetof(struct apple80211_key, wowl_kck_key) == 104);
```

新项目必须在 `Apple80211Adapter.cpp` 里保留同样的断言（按目标 SDK 调整），否则 airportd 传入的密钥会错位。

---

## 4. WPA2 四次握手与密钥路径

### 4.1 先纠正一个常见误解

`itlwm` 的 `USE_APPLE_SUPPLICANT` **只在 Big Sur / Mojave / High Sierra / Monterey / Catalina / Ventura target 定义**，Sonoma 14.4 与 Sequoia 15.2 target **不定义**。因此：

| 路径 | 谁做四次握手 | 驱动收到什么 |
| --- | --- | --- |
| macOS ≤13，`USE_APPLE_SUPPLICANT` | airportd | `setCIPHER_KEY` 的 PTK（flags=4）/GTK（flags=0） |
| Sonoma 14.4–15.1，Skywalk | 驱动内 net80211 | `setCIPHER_KEY` 的 PMK/MSK（32 B，cipher 6/7/9） |
| Sequoia 15.2+，WCL | 驱动内 MLME | WCL join 里的 32 B PSK/PMK；`installWCLKey` 只接受 PMK/MSK，拒绝 PTK/GTK |

`itlwm/AirportItlwm/WCL/WCL.cpp:363-390` 明确写着：

```cpp
// WCL's native user-client rejects PTK/GTK, and delivers a PMK/MSK
// instead. Use the existing net80211 four-way/group-key handshake.
```

**对本项目的影响**：在目标系统 15.7.5 上，不能依赖 airportd 做 WPA2 握手。必须在驱动里实现（或复用）四次握手，并把 PTK/GTK 通过 WMI `0x5009` 安装。

### 4.2 复用 `Ath10kSupplicant`

`Ath10kMac/src/shared/Ath10kSupplicant.hpp` 是一个与 UI 无关的纯 C++ 模板；本项目已将其复制到 `src/core/Ath10kSupplicant.hpp`，并用 `tests/test_supplicant.cpp` 的向量测试验证（宿主 CommonCrypto 后端）。

```cpp
template<class Crypto> class Supplicant {
    // begin(PMK, SNonce, station, bssid, RSN IE, length)
    // receive(EAPOL frame) -> Ignore / Reply / Keys / GroupKeys / PairKeys / Fatal
    // output[160]：要发回的 EAPOL 帧（M2/M4/GTK ACK）
    // keys[56]：PTK[16] + GTK[32] + group cipher + GTK index + GTK RSC[6]
};
```

它已经实现：

- PTK 派生（HMAC-SHA1，`Pairwise key expansion`，3 个 20 B 块，PTK 48 B）；
- M1 → M2（SNonce + RSN IE + MIC）；
- M3 校验（replay、MIC、AES Key Unwrap KDE、GTK/index/RSC）；
- M3 重传返回缓存 M4，不重复安装；
- GTK rekey（key-info `0x1382`，重复帧回缓存 ACK）；
- PTK rekey（M1 触发，未认证 M1 不破坏现有密钥）；
- 失败原因（`MIC inválido` 等，需改成中文/英文错误码）。

App 侧的 `Crypto` 是 CommonCrypto。kext 侧的内核实现已放在 `src/hal/Ath10kKernelCrypto.hpp`，`scripts/check-kernel-crypto.sh` 做编译期检查；接口如下：

```cpp
struct KernelCrypto {
    static bool hmac(const uint8_t *key, size_t keyLen,
                     const uint8_t *data, size_t dataLen, uint8_t out[20]) {
        SHA1_CTX ctx; SHA1Init(&ctx); ...
        // 标准 HMAC-SHA1：ipad/opad + SHA1
    }
    static bool aesDecrypt(const uint8_t *key, const uint8_t *in, uint8_t out[16]) {
        aes_decrypt_ctx ctx;
        if (aes_decrypt_key128(key, &ctx)) return false;
        return aes_decrypt(in, out, &ctx) == 0;
    }
    static bool random(uint8_t *out, size_t len) {
        read_random(out, (u_int)len);  // xnu <sys/random.h>
        return true;
    }
};
```

内核可用符号（已在本机 kext 链接验证）：

- `SHA1Init/SHA1Update/SHA1Final`（`<libkern/crypto/sha1.h>`，需先 `#include <sys/types.h>`）；
- `aes_decrypt_key128/aes_decrypt`（`<libkern/crypto/aes.h>`）；
- `read_random`（`<sys/random.h>`，用于 SNonce）。

**注意**：`aes.h` 会引入 `corecrypto/ccmode.h`，在 C++ 下产生 VLA 警告；用 `-Wno-vla-cxx-extension` 或把 AES 调用隔离到一个 `.c`/`extern "C"` 包装文件。

### 4.3 密钥安装映射（WMI）

| 来源 | 字段 | `KeyRequest` | WMI `0x5009` |
| --- | --- | --- | --- |
| Supplicant `keys[0..15]` | PTK | `Type::Pairwise`，cipher=4（CCMP） | key index 0，16 B |
| Supplicant `keys[16..47]` | GTK | `Type::Group`，cipher=`keys[48]` | key index `keys[49]`，16/32 B |
| Supplicant `keys[50..55]` | GTK RSC | `rsc` | 传给 WMI |
| WCL `installWCLKey` PMK/MSK | 32 B | **不安装**，只缓存/交给 supplicant | — |
| 旧系统 `setCIPHER_KEY` PTK/GTK | 16/32 B | 直接安装 | 同左 |

**TKIP 组密钥的 Michael MIC 顺序**：`Ath10kMac` 已修复（README:28），安装时两个 8 B MIC key 需要按固件期望顺序交换。新项目必须保留这个修复，并用 `tests/test_security.cpp` 的向量验证。

### 4.4 状态机

```text
Associating (assoc 成功)
  → PeerAssociating (0x4006 + 0x6005)
  → Authorizing (0x6004 + 0x5005 + ECHO)
  → Handshaking (port closed; EAPOL 放行)
      ├─ 收到 M1 → 生成 M2 → HTT TX (EAPOL)
      ├─ 收到 M3 → 校验 → setKey(PTK) → setKey(GTK) → 回 M4
      └─ WMI SECURITY_IND 确认 → port authorized
  → Connected (link up)
```

- `Handshaking` 期间，普通数据必须被丢弃或排队；EAPOL（EtherType `0x888e`）必须放行。
- EAPOL 必须走管理/控制路径，不能被固件当成普通数据加密；`Ath10kMac` 用 HTT TX flags `0x65`（管理）发送 EAPOL，RX 侧识别 `0x888e` 并转给 supplicant。
- 四次握手超时 15–30 s；M1 重传最多 3 次；失败后 deauth 并上报。
- 断开时清理 PTK/GTK/PN/SNonce/ANonce，`wipe` 所有密钥内存。

### 4.5 失败路径

| 场景 | 表现 | 处理 |
| --- | --- | --- |
| 密码错误 | M1 后无 M3，或 M3 MIC 失败 | 30 s 超时 → deauth → 上报 `APPLE80211_STATUS_*` |
| PMF 强制 | AP 要求 MFP，驱动未宣告 | 关联失败，UI 显示不支持 |
| WPA3/SAE | 驱动未宣告 SAE | UI 不提供连接或失败 |
| 密钥安装失败 | WMI 无 SECURITY_IND | 断开，记录 `key-install-timeout` |
| TKIP pairwise | 不支持 | 关联前拒绝，避免半连接 |
| GTK rekey 失败 | 旧 GTK 仍可用 | 保留旧 key，记录错误，不断开 |

### 4.6 测试向量

必须复刻 `Ath10kMac/tests/test_security.cpp` 的向量：

- PMK → PTK（已知 PMK/ANonce/SNonce/MAC，校验 48 B）；
- M1 → M2（校验 SNonce/RSN IE/MIC）；
- M3 → keys（校验 PTK/GTK/index/RSC）；
- M3 重传 → 缓存 M4；
- GTK rekey；
- 错误 MIC/错误 RSN/错误 GTK；
- TKIP group MIC 顺序。

这些测试在宿主机上用 `KernelCrypto` 的 host 版本（OpenSSL 或自带 SHA1/AES）运行，再在 kext 里用内核 crypto 跑同一向量。


## 5. 扫描与 BSS 缓存

### 5.1 数据流

```text
apple80211 SCAN_REQ
  → AirportAth10k::setSCAN_REQ
  → Ath10kDriver::scan(ScanRequest)
  → WMI SCAN_CHAN_LIST (0x3003)
  → WMI START_SCAN (0x3001)
  → firmware 扫描
  → WMI MGMT_RX_EVENT (0x7001) × N
  → Core::ScanCache::addOrUpdate(BssEntry)
  → WMI SCAN_COMPLETE
  → EventSink::onScanDone
  → airportd 轮询 getSCAN_RESULT
```

### 5.2 `BssEntry` 字段

```cpp
struct BssEntry {
    uint8_t bssid[6];
    uint8_t ssid[32];
    uint8_t ssidLength;
    bool hidden;
    uint16_t channel;          // advertised
    uint16_t rxChannel;
    uint8_t centerChannel;
    uint8_t width;             // 20/40/80
    int16_t rssiDbm;
    int16_t snr;
    uint16_t beaconInterval;
    uint16_t capability;
    uint8_t rsnIe[257];
    uint16_t rsnLength;
    uint8_t htCap[26];
    uint8_t vhtCap[12];
    uint8_t htOp[22];
    uint8_t vhtOp[5];
    uint64_t firstSeenMs;
    uint64_t lastSeenMs;
    uint32_t seenCount;
    bool supportsWPA2;
    bool supportsCCMP;
    bool supportsTKIPGroup;
};
```

### 5.3 缓存策略

- 容量 256（比 `Ath10kMac` 的 64 大；macOS 扫描列表可能更多）。
- 按 BSSID 去重；同 BSSID 更新 RSSI/IE/时间戳；隐藏 SSID 在后续 probe response 中补全。
- `beginScan(generation)`：标记旧条目为「上一代」，新结果写入新代；`finishScan` 后删除超过 2 代未见的条目。
- 排序：RSSI 降序；同 RSSI 按 5G 优先、BSSID 字典序。
- `getSCAN_RESULT` 使用稳定快照：扫描开始时复制一份索引数组，迭代期间不修改。
- 老化：`age > 60 s` 的条目不再返回，除非本次扫描重新见到。

### 5.4 隐藏 SSID

- Beacon 中 SSID IE 长度为 0 → `hidden=true`，`ssidLength=0`。
- 后续 probe response 带真实 SSID → 合并到同 BSSID 条目。
- `getSCAN_RESULT` 对 hidden 条目：`asr_ssid_len=0`，并在 `asr_ie_data` 中保留 RSN/HT 等 IE。
- `setASSOCIATE` 时如果 SSID 为空，使用 `BSSID` 强制指定。

### 5.5 2.4/5 GHz 与 DFS

- 2.4G：1–13；5G：36–165。
- DFS：52–144，v1 只被动扫描，不主动连接（`channelCanConnect=false`）。
- 5 GHz beacon 的 DS Parameter Set 修复必须保留：主信道 >14 时不要整帧拒绝，按 `Ath10kBSS.hpp:109-115,142-144` 的逻辑处理。
- 信道 flags：`APPLE80211_C_FLAG_2GHZ/5GHZ/ACTIVE/PASSIVE/DFS/20MHZ/40MHZ/80MHZ`。

---

## 6. 链路事件与 UI 同步

### 6.1 事件

| 事件 | 触发 | 上报 |
| --- | --- | --- |
| 扫描开始 | `setSCAN_REQ` | `postMessage(APPLE80211_M_SCAN_STARTED)`（如可用） |
| 扫描完成 | `onScanDone` | `postMessage(APPLE80211_M_SCAN_DONE)` |
| 关联开始 | `join()` | `postMessage(APPLE80211_M_ASSOC_STARTED)`（可选） |
| 关联成功 | `Authorizing` 完成 | `setLinkStatus(active)` + `postMessage(APPLE80211_M_LINK_CHANGED)` |
| BSSID 变化 | 重连/漫游 | `postMessage(APPLE80211_M_BSSID_CHANGED)` |
| RSSI 变化 | beacon/统计 | `postMessage(APPLE80211_M_RSSI_CHANGED)`（节流） |
| 断开 | deauth/beacon loss | `setLinkStatus(inactive)` + `postMessage(APPLE80211_M_LINK_CHANGED)` |
| 握手完成 | `setCIPHER_KEY` | `postMessage(APPLE80211_M_RSN_HANDSHAKE_DONE)` |

### 6.2 `setLinkStatus`

itlwm 的实现（`AirportItlwmV2.cpp:640-700`）：

```cpp
bool AirportItlwm::setLinkStatus(UInt32 status, ...) {
    if (status == currentStatus) return true;
    bool ret = super::setLinkStatus(status, activeMedium, speed, data);
    currentStatus = status;
    if (fNetIf) {
        if (status & kIONetworkLinkActive) {
            getCommandGate()->runAction(setLinkStateGated, (void*)kIO80211NetworkLinkUp, 0);
        } else if (!(status & kIONetworkLinkNoNetworkChange)) {
            ifq_flush(&ifq->if_snd);
            mq_purge(&ic_mgtq);
            getCommandGate()->runAction(setLinkStateGated, (void*)kIO80211NetworkLinkDown, (void*)deauth_reason);
        }
    }
    return ret;
}
```

新项目不需要 `ifq`/`mgtq`（没有 net80211），但要：

- 在 link down 时 flush TX 队列；
- 在 link up 时启动输出队列；
- 在 gate 内更新 `IO80211LinkState`，避免竞态。

### 6.3 速率/信道

- `getRATE`：从固件统计或最近 TX 完成描述符读取；未连接返回 0。
- `getCHANNEL`：`LinkInfo.channel` + flags。
- `getMCS`/`getVHT_MCS_INDEX_SET`：从协商结果读取。
- `getRSSI`：`snr - 95`（Linux 约定）或固件 RSSI；统一校准后使用。

---

## 7. 电源、国家码、监管

### 7.1 电源

- `setPowerState(Off)`：停止扫描/连接，`vdev down`，停 CE，释放 DMA；不要释放 PCI provider。
- `setPowerState(On)`：重新 `boot()`，等待 `WmiReady`，上报 `Down`；由 airportd 触发扫描。
- 不要在 `setPowerState` 里同步等待 3–5 秒；用 `thread_call` + `IOPMAckImplied` 延迟 ack。
- 睡眠期间的 WoWLAN 不支持；`setWakeOnMagicPacket` 返回 unsupported。

### 7.2 国家码

- `performCountryCodeOperation(kIO80211CountryCodeReset)`：重置为 world safe，重新下发 `PDEV_SET_REGDOMAIN 0x4001`。
- `setCOUNTRY_CODE`：保存国家码，更新 `ChannelPlan` 的可用信道/功率/DFS 标志，再下发 regdomain。
- v1 可用静态表（US/CN/JP/WW），不做完整 802.11d。
- 运行期改国家码时，如果当前连接信道不再允许，主动断开并提示。

### 7.3 监管与 DFS

- v1 不主动使用 DFS；扫描可以被动监听。
- `CARD_CAPABILITIES` 不要宣告 DFS 主动能力。
- 5 GHz 信道功率使用保守上限（10 dBm），板卡校准值优先。

---

## 8. WCL 适配细节（Sequoia 15.2+）

### 8.1 消息流

```text
airportd/WiFiAgent
   │  WCL message (scan/assoc/key/link)
   ▼
AirportAth10kSkywalkInterface (WCL methods)
   │  WclAdapter
   ▼
Ath10kDriver (scan/join/setKey/disconnect)
   │  events
   ▼
WclEvents → WCL message → airportd
```

### 8.2 必须实现的 WCL 方法

来自 `itlwm/AirportItlwm/WCL/WCL.cpp`：

| 方法 | 作用 | 映射 |
| --- | --- | --- |
| `setWCL_SCAN_REQ` | 扫描请求（含 SSID/信道/类型） | `Driver::scan` |
| `setWCL_SCAN_ABORT` | 取消扫描 | `Driver::cancelScan` |
| `setWCL_ASSOCIATE` | 关联候选（SSID/BSSID/RSN/key） | `Driver::join` |
| `setWCL_JOIN_ABORT` | 取消关联 | `Driver::disconnect` |
| `setWCL_LEAVE_NETWORK` | 断开 | `Driver::disconnect` |
| `installWCLKey` | PTK/GTK | `Driver::setKey` |
| `accessWCLRSN` | RSN IE 读写 | `JoinRequest.rsnIe` |
| `getWCL_BSS_INFO` | 当前 BSS 信息 | `LinkInfo` |
| `getWCL_EXTENDED_BSS_INFO` | 扩展 BSS 信息 | `BssEntry` |
| `getWCL_CHANNELS_INFO` | 信道信息 | `ChannelPlan` |
| `getWCL_TRAFFIC_COUNTERS` | 流量计数 | `Stats` |
| `setWCL_LINK_STATE_UPDATE` | 链路状态更新 | `setLinkStatus` |
| `handleWCLEvent` | 事件分发 | `EventSink` |

### 8.3 WCL 结构体与静态断言

`WCL.hpp` 里的关键常量：

```cpp
enum Message : uint32_t {
    ResetInterface = 49,
    DriverAvailable = 55,
    ScanResult = 201,
    Deauth = 203,
    AssocComplete = 211,
    FirstBeacon = 212,
    ConnectComplete = 213,
    JoinAbortComplete = 214,
    LinkStatus = 216,
    LqmUpdate = 39,
    ScanDone = 237
};
```

以及 `SequoiaLqmUpdate`（0x150）、`LqmBeaconUpdate`（0x1dc）、`DriverAvailability`（0xf8）等 `static_assert`。新项目必须在 `WclProtocol.hpp` 中保留这些断言，并在编译期按 `__IO80211_TARGET` 分支。

### 8.4 WCL 的坑

1. **结构体偏移是逆向的**：不要用 `#pragma pack` 猜测；用 `static_assert` 锁定。
2. **消息号可能随小版本变化**：在 `WclProtocol.hpp` 顶部集中定义，禁止散落。
3. **扫描结果需要 `FirstBeacon`/`ScanResult` 两条消息**：只发一条可能导致 UI 不显示。
4. **关联完成需要 `AssocComplete` + `ConnectComplete` + `LinkStatus`**：顺序/字段错会导致 UI 卡在「正在连接」。
5. **WCL 不把 PTK/GTK 交给驱动**：`installWCLKey` 只接受 PMK/MSK（cipher 6/7/9，32 B），用于企业/SAE 缓存；WPA2-PSK 的 PTK/GTK 必须由驱动在四次握手后自行派生并安装。适配层要区分「加入请求里的 PSK/PMK」和「企业模式的 PMK/MSK」。
6. **国家码更新是异步的**：`deferWCLCountryUpdate` 用 workqueue + 延迟，避免在 gate 内阻塞。
7. **不要在没有 `portAuthorized` 时上报 `LinkStatus=Up`**：airportd 会提前发 DHCP，导致失败。

### 8.5 版本分支

```cpp
#if __IO80211_TARGET == __MAC_15_2
  // Sequoia 15.2–15.x
#elif __IO80211_TARGET >= __MAC_26_0
  // Tahoe 26.x（后续）
#else
#error "unsupported IO80211 target"
#endif
```

每个分支保留独立的 `WclProtocol` 结构体与 `static_assert`；不要用运行时 `if` 兼容不同布局。

---

## 9. 构建与头文件策略

### 9.1 为什么不把 Apple 头文件提交到仓库

`itlwm/include/Airport/*` 是 Apple 私有头文件的整理版，随 macOS 版本变化，且再分发条款不明确。新项目采用：

- 开发期：`scripts/sync-io80211-headers.sh` 从本地 `../itlwm/include` 同步到 `build/io80211-include/`（构建产物，不提交）。
- 发布期：从目标 macOS SDK/`IO80211Family.kext` 提取，配合法律审查；或者要求构建者自备 itlwm checkout。
- CI：固定 itlwm commit/哈希，头文件不一致时失败。

### 9.2 Makefile 关键变量

```make
REF_ROOT       ?= ..
MKSDK          ?= $(REF_ROOT)/Ath10kMac/MacKernelSDK
IO80211_INCLUDE?= $(REF_ROOT)/itlwm/include
FW_DIR         ?= $(REF_ROOT)/Ath10kMac/firmware/QCA9377/hw1.0
IO80211_TARGET ?= __MAC_15_2
AIRPORT_WCL    ?= 1
```

### 9.3 两个构建

| 构建 | 宏 | 说明 |
| --- | --- | --- |
| `make kext` | legacy | `__IO80211_TARGET=__MAC_14_0`，用于早期 bring-up |
| `make kext-sequoia` | WCL | `AIRPORT_WCL=1`、`IO80211FAMILY_V2=1`、`__MAC_15_2` |

不要在同一个二进制里混用两套接口。

## 10. 原生适配的验收清单

- [ ] 系统菜单栏出现 Wi-Fi 图标。
- [ ] 扫描列表包含 2.4/5G AP，SSID/BSSID/RSSI/信道/加密正确。
- [ ] 点击 AP 输入密码后，系统显示「正在连接」→「已连接」。
- [ ] DHCP 自动获取地址。
- [ ] 菜单栏显示正确的信号强度/速率。
- [ ] 断开后列表仍可用，重连成功。
- [ ] 睡眠/唤醒后 UI 状态正确。
- [ ] 控制台无 `IO80211`/`apple80211` 相关 panic。
- [ ] 不加载配套 App。
- [ ] `log show` 中没有密钥/密码泄露。