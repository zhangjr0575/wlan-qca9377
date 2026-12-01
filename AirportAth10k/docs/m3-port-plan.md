# M3 正式移植计划

目标：把 Ath10kMac 已验证的 STA 连接状态机移植到 AirportAth10k，
完成 ace13 的 AUTH / ASSOC / WPA2 / 数据面。

## 源文件

- Ath10kMac/src/kext/Ath10kConnection.hpp  (1612 行)
- Ath10kMac/src/kext/Ath10kRxSetup.hpp     (195 行)
- Ath10kMac/src/kext/Ath10kRX.hpp
- Ath10kMac/src/kext/Ath10kNetwork.cpp     (1278 行)

只读引用，不修改 Ath10kMac。

## 阶段

### P0 纯逻辑
- [x] M3Stage 状态机骨架
- [x] parseHttPeerMap()
- [x] buildConnectionWMI Peer/PeerAssoc 帧逐字段对照（与参考逐字节一致）
- [x] M3Stage / peer-map 纯逻辑骨架
- [ ] peer map / VDEV_UP / PEER_ASSOC 顺序单元测试

### P1 HTT RX
- [x] CE1 runtime RX slot 生命周期（peer-map 已真机到达）
- [x] HTT T2H type 3 peer-map（0.25.9 真机 PeerMapped=1）
- [x] HTT RX_RING_CFG：2048 ring / 1023 pool / endpoint 1 / 完成检查（0.25.1）
- [ ] HTT RX_IND / RX_PADDR_IND
- [ ] htt_rx_desc_v1 MPDU offset

### P2 AUTH/ASSOC
- [x] 802.11 auth TX（0.26.6 真机 AuthStatus=0）
- [x] auth response（WMI MGMT 0x7001，0.26.6）
- [x] assoc request/response（0.27.3 真机 AssocStatus=0）
- [x] WMI PEER_ASSOC / VDEV_UP（0.28.0 发送完成）

### P3 WPA2
- [x] EAPOL TX/RX（0.29.8 真机 msg2/msg4 已发出）
- [x] 4-way handshake（0.29.8 真机 Wpa2Result=2）
- [x] key install / port authorize（0.29.8 真机 PTK/GTK/Authorized=1）

## 验收

```text
connect ace13 -> PeerMapped=Yes  [0.25.9]
auth-wait -> AuthStatus=0        [0.27.3]
assoc -> AssocStatus=0           [0.27.3]
WPA2 -> authorized               [0.29.8]
```

## 当前阻塞

WPA2 已在 BootProbe 诊断链路打通；下一阶段是把这条链路接入正式
WCL/IO80211 数据面（HTT RX_IND、Ethernet 收发、DHCP/ARP、WCL 状态机）。
