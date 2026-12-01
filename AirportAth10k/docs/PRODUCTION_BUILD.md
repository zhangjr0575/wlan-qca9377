# Sequoia 生产驱动构建与验收

正式生产驱动是嵌入式参考架构中的 `AirportItlwm-Sequoia` Xcode scheme，而不是顶层 Makefile 的 legacy `kext` 或独立 V2 skeleton。

## 目标配置

- Xcode project：`refport/itlwm/itlwm.xcodeproj`
- Scheme：`AirportItlwm-Sequoia`
- Configuration：`Release`
- Architecture：`x86_64`
- Deployment target：macOS 15.2+
- IO80211 target ABI：`__MAC_15_2`
- Defines：`AIRPORT_WCL`、`AIRPORT_ATH10K`、`IO80211FAMILY_V2`
- Bundle identifier：`io.github.airportath10k.AirportAth10kRef`
- QCA9377 PCI match：`0x0042168c`

Sequoia 目标的生产编译路径包含 `Ath10kHal.cpp`、WCL 与 Skywalk 适配层。不要用 `make kext` 的 legacy 产物代替此 bundle。

## 构建命令

在 macOS + Xcode 环境中，从 `AirportAth10k/` 目录运行：

```sh
make production-sequoia
```

脚本使用同级 `../Ath10kMac/MacKernelSDK`（可通过 `MAC_KERNEL_SDK_ROOT` 覆盖）。由于现有 Xcode project 将 `libkmod.a` 引用为 `MacKernelSDK/Library/x86_64/libkmod.a`，若项目目录中还没有 `refport/itlwm/MacKernelSDK`，脚本会为本次构建创建一个临时、被 `.gitignore` 排除的符号链接，并在退出时移除；已有目录/链接不会被覆盖。

产物路径：

```text
build/sequoia/Products/Release/Sequoia/AirportItlwm.kext
```

## 验收内容

构建结束后自动运行 `scripts/check-sequoia-kext.sh`，验证：

1. kext bundle 与 Info.plist 存在且 plist 语法有效；
2. 可执行文件为 x86_64-only；
3. bundle ID 和 NetworkController personality 正确；
4. `IOClass=AirportItlwm`；
5. IOPCIMatch 包含 QCA9377 的 `0x0042168c`；
6. OSBundleLibraries 包含 IO80211Family、IONetworkingFamily 与 IOSkywalkFamily；
7. 输出可执行文件 SHA-256，便于构建、暂存与真机日志对照。

也可单独对已有 bundle 运行：

```sh
sh scripts/check-sequoia-kext.sh build/sequoia/Products/Release/Sequoia/AirportItlwm.kext
```

`make check` 已纳入 `check-production`，因此普通完整检查也会构建并验收正式 Sequoia bundle。

## 边界

这些步骤只构建和静态检查 kext，不会加载驱动、不修改 OpenCore/EFI、不重启设备，也不证明真机已完成扫描、关联、WPA2 或 DHCP。真机行为仍以对应日期的 `docs/PROGRESS.md` 与用户测试结果为准。
