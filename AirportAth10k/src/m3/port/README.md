# M3 参考实现移植工作区

本目录只读复制自 Ath10kMac，原工程不做修改。

文件：

- Ath10kConnection.hpp — LinkStage / peer / auth / assoc / WPA2 状态
- Ath10kRxSetup.hpp — HTT RX stage / peer-map / RX_IND
- Ath10kRX.hpp — HTT RX 描述符与 802.11 解析
- Ath10kNetwork.cpp — HTT TX / RX 运行时

移植顺序：

1. 统一 namespace 与类型（Ath10k vs Ath10kCore）；
2. 替换 `Ath10kPCIDevice` 依赖为 `M3PortContext` 接口；
3. 先编译 `parseHTTSetup` + peer-map；
4. 再接 CE1 runtime RX 与 HTT TX completion；
5. 最后接 AUTH/ASSOC/EAPOL。

约束：不在 BootProbe 上继续加探测命令；所有新状态进入 `src/m3`。
