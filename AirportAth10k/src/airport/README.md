# Airport 适配层

当前只有 **legacy** 路径（macOS 14 / 15.1）：

- `AirportAth10k`：IO80211Controller 骨架，默认 `Ath10kSkeletonEnabled=false`，不挂接口。
- `AirportAth10kInterface`：IO80211Interface，EAPOL 走 IO80211 inputPacket。
- `wcl/WclProtocol.hpp`：Sequoia 15.2+ WCL 协议常量/结构体，已有 static_assert 与宿主机测试。

## M2 待补

1. `AirportAth10kV2`：`IO80211ControllerV2` + Skywalk 路径（Sonoma 14.4+）。
2. `AirportAth10kSkywalk`：`IO80211InfraProtocol` 实现；核心方法接 `Ath10kDriver`，其余返回 unsupported。
3. `AirportAth10kEthernetInterface`：Skywalk provider shim（参考 itlwm 的 `getProvider()` workaround）。
4. `IOPCIEDeviceWrapper`：Sequoia provider。
5. `wcl/WclAdapter`：WCL 消息 ↔ `Ath10kDriver`。
6. `Apple80211Adapter`：ioctl 结构体 ↔ core 类型。

## 关键约束

- 不要在一个二进制里混用 legacy 与 Skywalk/WCL 头文件。
- `__IO80211_TARGET` 必须与部署目标一致。
- `apple80211_key` 的 offset 断言必须保留。
- WCL 结构体偏移必须 `static_assert`，运行时长度不符要返回 unsupported，不能崩。
- 不打印密钥/EAPOL 内容。
