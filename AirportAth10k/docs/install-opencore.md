# 使用 OpenCore 测试 AirportAth10k

> **首次测试不要替换可用的内置 EFI。** 请保留可恢复的备份，并先通过独立的 USB EFI 启动。

## 1. 构建

```sh
cd AirportAth10k
make check-refs
make probe      # 先验证 PCI/BAR0/chip ID
make kext       # 当前为编译骨架，默认不挂接口
```

产物：

- `build/Ath10kProbe.kext`
- `build/AirportAth10k.kext`

## 1b. 一键部署到 EFI（推荐）

脚本：[scripts/deploy-efi.sh](../scripts/deploy-efi.sh)

```sh
# 只校验，不写文件
sudo sh scripts/deploy-efi.sh --disk diskXsY build/Ath10kProbe.kext --dry-run

# 复制 kext，并更新 OpenCore 的 Kernel -> Add
sudo sh scripts/deploy-efi.sh --disk diskXsY build/Ath10kProbe.kext     --add-config --disable-conflicts
```

脚本会：

- 校验目标分区 `Content=EFI`、FAT、挂载点、剩余空间；
- 校验 `EFI/OC/OpenCore.efi` 是 PE32+ EFI 程序；
- 校验 `config.plist` 可解析且包含 `Kernel.Add` / `Misc.Boot` / `UEFI`；
- 默认拒绝内置 EFI，必须显式 `--allow-internal`；
- 覆盖前把旧 `config.plist` 和同名 kext 备份到
  `EFI/OC/AirportAth10k-Backups/<timestamp>/`；
- 默认只复制文件，加 `--add-config` 才修改 `Kernel -> Add`；
- 发现已启用的 `AirportItlwm` / `Ath10kMac` / 其他 Ath10k probe 时默认拒绝，
  需要 `--disable-conflicts` 或 `--allow-conflicts`。

不指定 `--disk` 时只自动选择**唯一的外置 EFI**；有多个 EFI 会要求显式指定。
已挂载的 EFI 可以用 `--mount /Volumes/EFI`。

## 1c. 在 config.plist 中关闭 SIP

`csr-active-config` 是 OpenCore 写入 NVRAM 的 32 位 data。要彻底关闭 SIP，使用 `0x0FFF`，即 little-endian 字节 `FF 0F 00 00`，base64 为 `/w8AAA==`。

需要同时出现在 `NVRAM -> Add` 和 `NVRAM -> Delete`：

```xml
<key>NVRAM</key>
<dict>
    <key>Add</key>
    <dict>
        <key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>
        <dict>
            <key>csr-active-config</key>
            <data>/w8AAA==</data>
        </dict>
    </dict>
    <key>Delete</key>
    <dict>
        <key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>
        <array>
            <string>csr-active-config</string>
        </array>
    </dict>
</dict>
```

也可以用部署脚本自动改：

```sh
sudo sh scripts/deploy-efi.sh --disk disk0s1 --allow-internal \
    build/Ath10kProbe.kext --add-config --disable-conflicts --sip-off --yes
```

脚本会先备份 `config.plist`，再设置 `csr-active-config=FF0F0000`，失败会恢复备份。

重启后检查：

```sh
csrutil status
csrutil authenticated-root status
```

> `0x0FFF` 会关闭全部 SIP 位，包括未签名 kext、未认证 root、调试、DTrace、NVRAM 等保护；这是降低系统安全性的操作，只在测试机使用。
>
> SIP 关闭不等于 AMFI 关闭。如果未签名 kext 仍被拒绝，再考虑 `amfi_get_out_of_my_way=1` 或 OpenCore 的 `Misc -> Security -> SecureBootModel = Disabled`，不要在生产机使用。

## 2. 只读诊断（推荐第一步）

1. 将 `build/Ath10kProbe.kext` 复制到 USB EFI 的 `EFI/OC/Kexts/`。
2. 在 `config.plist` 的 `Kernel -> Add` 添加：

```text
Arch:          x86_64
BundlePath:    Ath10kProbe.kext
ExecutablePath:Contents/MacOS/Ath10kProbe
PlistPath:     Contents/Info.plist
Enabled:       True
```

3. 从 USB EFI 启动。
4. 检查：

```sh
kmutil showloaded --list-only | grep -i ath10k
ioreg -r -l -c Ath10kPciProbe
```

期望属性：

```text
Ath10kProbeVendor           = 0x168c
Ath10kProbeDevice           = 0x0042
Ath10kProbeSubsystemVendor  = 0x144d
Ath10kProbeSubsystem        = 0x4133
Ath10kProbeChipRevision     = 1
Ath10kProbeBar0Length       >= 0x40000
```

如果 subsystem 不是 `144d:4133`，诊断 kext 会拒绝附着；不要继续使用 Samsung 固件/board。

## 2b. 唤醒/冷复位/chip ID 复核（M1 前置）

> **会复位 Wi-Fi 设备**。只在 USB EFI、且没有其它 Wi-Fi kext 同时加载时使用。

1. `make bootprobe`；
2. 将 `build/Ath10kBootProbe.kext` 复制到 USB EFI 的 `EFI/OC/Kexts/`；
3. 在 `Kernel -> Add` 添加（ExecutablePath `Contents/MacOS/Ath10kBootProbe`）；
4. 从 USB EFI 启动；
5. 检查 `ioreg -r -l -c Ath10kPciDevice`：`Ath10kBootProbeStage=target-init-ok`、`Ath10kBootProbePostChipRevision=1`。

如果失败，保留 `Ath10kBootProbeError` 与 `log show` 输出，不要继续加载其它 Wi-Fi kext。

## 3. 原生接口骨架（M0 不建议真机日常使用）

`AirportAth10k.kext` 当前只验证 IO80211 对象/ioctl 编译，默认 `Ath10kSkeletonEnabled=false`，不会挂接口。它使用 macOS 14 legacy 头文件，在 Sequoia 15.x（Darwin 24+）上 `probe` 会主动拒绝附着；Sequoia 构建在 M2 用 WCL target 提供。若要在实验机上验证对象创建：

1. 复制 `build/AirportAth10k.kext` 到 USB EFI 的 `EFI/OC/Kexts/`；
2. 在 `Kernel -> Add` 添加（ExecutablePath `Contents/MacOS/AirportAth10k`）；
3. 将 Info.plist 中 `Ath10kSkeletonEnabled` 改为 `true`（仅实验机）；
4. 从 USB EFI 启动，检查 `ioreg -r -l -c AirportAth10k` 与 `log show`。

**它不会扫描/连接**；不要用它替代正常 Wi-Fi。

## 4. 与其它 Wi-Fi kext 的冲突

- 同一时间只允许一个匹配 `168c:0042` 的 kext。
- 不要同时注入 `Ath10kMac.kext`、`Ath10kProbe.kext`、`AirportAth10k.kext`。
- 如果系统自带其它 Wi-Fi kext 匹配该 PCI ID（例如 `com.zxystd.AirportItlwm` 的 `hw-probe` personality 也包含 `0x0042168c`），在 USB EFI 的 `config.plist` 中禁用/Block 它，或使用独立的测试 EFI。
- 不要在正在使用的系统中直接卸载当前 Wi-Fi 驱动；先准备可回滚的 USB EFI。

## 5. 验证后

- 确认 `make check-refs` 仍通过；
- 记录 `docs/test-log/`；
- 在考虑改内置 EFI 前，至少完成 3 次 USB 启动、1 次卸载、1 次睡眠/唤醒。

## 6. 注意

- 本项目只出 x86_64 kext，Apple Silicon 无法加载。
- 不要在唯一/生产机上关闭 SIP/AMFI；仅测试机可按 1c 操作，并知悉安全风险。
- 不要在生产/唯一工作机上首次测试。
- 不要上传未脱敏的 EFI/config.plist/日志。