/*
 * Ath10kHal.cpp
 *
 * QCA9377 (ath10k) net80211 HAL。
 *
 * 当前进度：
 *   M0    ✅ 走通骨架（net80211 附着 + 原生 Wi-Fi 接口可见）
 *   M0.1a ✅ 硬件探测（BAR0 映射成功，MMIO 可读；实测读到 0xDEADBEEF 说明芯片未唤醒）
 *   M0.1b ✅ 目标唤醒 + 冷复位 + 重新读取芯片 ID
 *
 * M0.1b 序列（对齐 Linux ath10k / Ath10kMac 的 probeTarget 前段）：
 *   1. 关闭 PCIe ASPM（复位窗口内链路抖动会导致唤醒失败）
 *   2. 先直接读一次 SOC_CHIP_ID
 *   3. 若为哨兵值：断言 SOC_WAKE → 轮询 RTC_STATE 直到 ON
 *   4. 冷复位：拉高 SOC_GLOBAL_RESET 20ms → 拉低 20ms
 *   5. 再次唤醒 → 重新读 SOC_CHIP_ID
 *   6. 收尾：释放 SOC_WAKE、恢复 ASPM
 *
 * 安全性：只操作唤醒/复位/时钟相关的 PCIe 与 RTC 寄存器，
 *         不配置 CE ring、不启停 DMA、不下载固件（那些属 M0.1c）。
 */

#include "Ath10kHal.hpp"
// 14 MB 的 board/firmware 二进制数组：只在本 TU 编译一次
#include "payload/Ath10kPayload.hpp"

#include <stdarg.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOTimerEventSource.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>

// net80211 自带的 IEEE 802.11i PBKDF2-SHA1（同一个 target 已链接，
// 见 itlwm/itl80211/openbsd/crypto/sha1-pbkdf2.c）。该 C 文件在本 target
// 以 C++ 编译，声明必须保持 C++ linkage，否则会错误引用 _pbkdf2_sha1。
int pbkdf2_sha1(const char *passphrase, const unsigned char *ssid,
                size_t ssid_len, int iterations,
                unsigned char *buf, size_t buflen);

#define super ItlHalService
OSDefineMetaClassAndStructors(Ath10kHal, ItlHalService)

// PCI 配置空间常量（避免依赖不同 SDK 的符号名）
static constexpr UInt8  kPCICapExpress       = 0x10;  // PCI Express Capability
static constexpr UInt8  kPCIeLinkControlOff  = 0x10;  // Link Control (相对 PCIe cap)
static constexpr UInt16 kPCIeLinkASPMBars    = 0x0003;// L0s | L1
static constexpr UInt16 kPCICfgSubsystemVen  = 0x2c;
static constexpr UInt16 kPCICfgSubsystemId   = 0x2e;

// ---------------------------------------------------------------------------
// 属性发布工具
// ---------------------------------------------------------------------------
static void publishNumber(IOService *service, const char *key, UInt64 value)
{
    if (!service || !key)
        return;
    // 显式走 64 位无符号重载，避免 32 位值被按有符号扩展（M0.1a 踩过的坑）
    OSNumber *number = OSNumber::withNumber((unsigned long long)value, 64);
    if (!number)
        return;
    service->setProperty(key, number);
    number->release();
}

static void publishString(IOService *service, const char *key, const char *value)
{
    if (!service || !key || !value)
        return;
    OSString *string = OSString::withCString(value);
    if (!string)
        return;
    service->setProperty(key, string);
    string->release();
}

static void publishHex32(IOService *service, const char *key, UInt32 value)
{
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "0x%08x", value);
    publishString(service, key, buffer);
}

// 极简字符串相等（kext 里不引入 strcmp 依赖）
static bool ath10kStrEq(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

// 扫描失败分级：
//   软失败（固件完成但 reason!=0 / 收集超时）→ 退避后重试；
//   其余（build/rx-arm/CE3/credit/doorbell/前置命令）→ 说明 WMI 通路已经不可用，
//   立刻熔断，绝不再发命令（r0 就是在这种状态里反复重试把系统拖死的）。
static bool ath10kScanFailureIsFatal(const char *status)
{
    if (!status)
        return true;
    if (ath10kStrEq(status, "timeout"))
        return false;
    if (ath10kStrEq(status, "complete-with-reason"))
        return false;
    return true;
}

// SSID 是二进制字段：只保留可打印 ASCII，其余替换为 '.'，
// 避免控制字符把 ioreg / 终端输出搞乱。
static void sanitizeSsid(const UInt8 *src, UInt32 len, char *out, UInt32 capacity)
{
    if (!out || capacity == 0)
        return;
    UInt32 n = 0;
    for (UInt32 i = 0; src && i < len && n + 1 < capacity; ++i) {
        const UInt8 c = src[i];
        out[n++] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
    }
    out[n] = 0;
}

// ---------------------------------------------------------------------------
// 板卡匹配
// ---------------------------------------------------------------------------
bool Ath10kHal::
ath10k_match(IOPCIDevice *device)
{
    if (!device)
        return false;
    const UInt16 vendor = device->configRead16(kIOPCIConfigVendorID);
    const UInt16 dev    = device->configRead16(kIOPCIConfigDeviceID);
    return Ath10k::isSupportedDevice(vendor, dev);
}

// ---------------------------------------------------------------------------
// M0.1b：PCIe ASPM
// ---------------------------------------------------------------------------
bool Ath10kHal::
disableASPM()
{
    aspmDisabled = false;
    pcieLinkControlBefore = 0xffff;
    pcieLinkControlAfter  = 0xffff;
    pcieCapOffset = 0;

    if (!pciNub)
        return false;

    UInt8 cap = 0;
    if (!pciNub->findPCICapability(kPCICapExpress, &cap) || cap == 0) {
        IOLog("Ath10kHal: ASPM skip (no PCIe capability)\n");
        return false;
    }
    pcieCapOffset = cap;

    const UInt8 offset = static_cast<UInt8>(cap + kPCIeLinkControlOff);
    pcieLinkControlBefore = pciNub->configRead16(offset);
    const UInt16 desired  = static_cast<UInt16>(pcieLinkControlBefore & ~kPCIeLinkASPMBars);
    pciNub->configWrite16(offset, desired);
    pcieLinkControlAfter = pciNub->configRead16(offset);

    aspmDisabled = ((pcieLinkControlAfter & kPCIeLinkASPMBars) == 0);
    IOLog("Ath10kHal: PCIe LinkControl before=0x%04x after=0x%04x aspm=%s\n",
          pcieLinkControlBefore, pcieLinkControlAfter,
          aspmDisabled ? "disabled" : "still-enabled");
    return aspmDisabled;
}

void Ath10kHal::
restoreASPM()
{
    if (!pciNub || pcieCapOffset == 0)
        return;
    const UInt8 offset = static_cast<UInt8>(pcieCapOffset + kPCIeLinkControlOff);
    const UInt16 current = pciNub->configRead16(offset);
    const UInt16 restored = static_cast<UInt16>(
        (current & ~kPCIeLinkASPMBars) | (pcieLinkControlBefore & kPCIeLinkASPMBars));
    pciNub->configWrite16(offset, restored);
    IOLog("Ath10kHal: PCIe LinkControl restored=0x%04x\n", pciNub->configRead16(offset));
}

// ---------------------------------------------------------------------------
// M0.1b：目标唤醒
// ---------------------------------------------------------------------------
bool Ath10kHal::
wakeTarget()
{
    wakeSucceeded = false;
    wakeDelayUs   = 0;
    rtcStateAfter = 0xffffffffu;

    if (!regs.attached())
        return false;

    const auto &layout = Ath10k::kQca6174RegisterLayout;
    const UInt32 rtcOffset  = Ath10k::rtcStateOffset(layout);
    const UInt32 wakeOffset = Ath10k::socWakeOffset(layout);

    if (!regs.read32(rtcOffset, rtcStateBefore)) {
        IOLog("Ath10kHal: wake ERROR RTC_STATE unreadable offset=0x%08x\n", rtcOffset);
        return false;
    }
    IOLog("Ath10kHal: wake RTC_STATE before=0x%08x state=%u\n",
          rtcStateBefore, Ath10k::rtcStateValue(rtcStateBefore));

    // Linux __ath10k_pci_wake() 即使已醒也会断言 SOC_WAKE
    if (!regs.write32(wakeOffset, Ath10k::kPcieSocWakeMask)) {
        IOLog("Ath10kHal: wake ERROR cannot write SOC_WAKE\n");
        return false;
    }
    wakeAsserted = true;

    UInt32 total = 0;
    UInt32 step  = 5;
    UInt32 value = 0xffffffffu;

    while (total < Ath10k::kWakeTimeoutUs) {
        if (!regs.read32(rtcOffset, value)) {
            IOLog("Ath10kHal: wake ERROR RTC_STATE became unreadable\n");
            break;
        }
        if (Ath10k::rtcStateValue(value) == layout.rtcStateValueOn) {
            rtcStateAfter = value;
            wakeDelayUs   = total;
            wakeSucceeded = true;
            IOLog("Ath10kHal: wake OK RTC_STATE=0x%08x delay=%u us\n", value, total);
            return true;
        }
        IODelay(step);
        total += step;
        if (step < 50)
            step += 5;
    }

    rtcStateAfter = value;
    wakeDelayUs   = total;
    IOLog("Ath10kHal: wake TIMEOUT RTC_STATE=0x%08x after=%u us\n", value, total);
    return false;
}

void Ath10kHal::
releaseTargetWake()
{
    if (!wakeAsserted)
        return;
    const UInt32 wakeOffset = Ath10k::socWakeOffset(Ath10k::kQca6174RegisterLayout);
    if (regs.write32(wakeOffset, Ath10k::kPcieSocWakeReset))
        IOLog("Ath10kHal: wake released SOC_WAKE=0\n");
    else
        IOLog("Ath10kHal: wake release ERROR\n");
    wakeAsserted = false;
}

bool Ath10kHal::
ensureTargetAwake(const char *stage)
{
    if (!regs.attached())
        return false;

    const auto &layout = Ath10k::kQca6174RegisterLayout;
    UInt32 rtc = 0xffffffffu;
    const bool readable = regs.read32(Ath10k::rtcStateOffset(layout), rtc);
    const bool on = readable && Ath10k::rtcStateValue(rtc) == layout.rtcStateValueOn;
    lastRtcState = rtc;
    lastRtcReadable = readable;

    if (on) {
        targetAwake = true;
        // Linux 在 power_up 之后一直保持 SOC_WAKE 断言；我们同样保持，
        // 否则 SOC 会在空闲后自行睡下去，后续 CE 寄存器读取会变成 0xDEADBEEF。
        if (!wakeAsserted) {
            const UInt32 wakeOffset = Ath10k::socWakeOffset(layout);
            if (regs.write32(wakeOffset, Ath10k::kPcieSocWakeMask))
                wakeAsserted = true;
        }
        return true;
    }

    targetAwake = false;
    ++wakeRetries;
    IOLog("Ath10kHal: target asleep before %s (RTC_STATE=0x%08x readable=%d), re-waking #%u\n",
          stage ? stage : "?", rtc, (int)readable, wakeRetries);

    // ASPM 若被恢复过，唤醒窗口里链路不稳会失败
    if (!aspmDisabled)
        disableASPM();
    return wakeTarget();
}

// ---------------------------------------------------------------------------
// M0.1b：冷复位
// ---------------------------------------------------------------------------
bool Ath10kHal::
quiesceTargetForTeardown()
{
    // CE ring 已编程或 HTT RX_RING_CFG 已尝试提交时，固件可能持有 host DMA 地址。
    // 此时必须先复位 target，不能仅靠停止 host worker 就释放 DMA 内存。
    const bool targetMayAccessHostMemory = cePipesMayBeActive || cePipesProgrammed || httSetupStage >= 2;
    if (!targetMayAccessHostMemory) {
        IOLog("Ath10kHal: teardown quiesce skipped (no target-owned DMA rings)\n");
        return true;
    }

    if (!regs.attached()) {
        IOLog("Ath10kHal: teardown quiesce FAILED (BAR0 unavailable; DMA retained)\n");
        return false;
    }

    const UInt32 offset = Ath10k::globalResetOffset(Ath10k::kQca6174RegisterLayout);
    UInt32 before = 0xffffffffu;
    if (!regs.read32(offset, before) || before == 0xffffffffu) {
        IOLog("Ath10kHal: teardown quiesce FAILED (SOC_GLOBAL_RESET unreadable; DMA retained)\n");
        return false;
    }

    // Linux ath10k 的 cold-reset 注释明确指出该寄存器会把 Target（包括 PCIe）置于 RESET，
    // 且 reset 后 PCIe 访问需等待至少 20ms。这里有意不 deassert：detach 不会重新启动固件，
    // 保持 target reset 才能确保它不会重新运行并访问即将释放的 host DMA 地址。
    if (!regs.write32(offset, before | Ath10k::kSocGlobalResetMask)) {
        IOLog("Ath10kHal: teardown quiesce FAILED (reset assertion write failed; DMA retained)\n");
        return false;
    }
    IOSleep(Ath10k::kColdResetDelayMs);

    // 重要：从此不再访问 target MMIO，也不执行 CE deinit/readback；PCIe 处于 reset。
    targetAwake = false;
    wakeAsserted = false;
    cePipesMayBeActive = false;
    cePipesProgrammed = false;
    IOLog("Ath10kHal: teardown quiesce COMPLETE (target held in reset; DMA release permitted)\n");
    return true;
}

bool Ath10kHal::
coldResetTarget()
{
    coldResetDone = false;
    globalResetBefore = 0xffffffffu;
    globalResetAfter  = 0xffffffffu;

    if (!regs.attached())
        return false;

    const UInt32 offset = Ath10k::globalResetOffset(Ath10k::kQca6174RegisterLayout);
    if (!regs.read32(offset, globalResetBefore) || globalResetBefore == 0xffffffffu) {
        IOLog("Ath10kHal: cold reset ERROR read SOC_GLOBAL_RESET=0x%08x\n", globalResetBefore);
        return false;
    }

    const UInt32 asserted   = globalResetBefore | Ath10k::kSocGlobalResetMask;
    const UInt32 deasserted = globalResetBefore & ~Ath10k::kSocGlobalResetMask;

    if (!regs.write32(offset, asserted)) {
        IOLog("Ath10kHal: cold reset ERROR assert failed\n");
        return false;
    }
    IOSleep(Ath10k::kColdResetDelayMs);

    if (!regs.write32(offset, deasserted)) {
        IOLog("Ath10kHal: cold reset ERROR deassert failed\n");
        return false;
    }
    IOSleep(Ath10k::kColdResetDelayMs);

    if (!regs.read32(offset, globalResetAfter)) {
        IOLog("Ath10kHal: cold reset ERROR readback failed\n");
        return false;
    }

    coldResetDone = ((globalResetAfter & Ath10k::kSocGlobalResetMask) == 0);
    IOLog("Ath10kHal: cold reset before=0x%08x after=0x%08x %s\n",
          globalResetBefore, globalResetAfter, coldResetDone ? "PASS" : "FAIL");
    return coldResetDone;
}

// ---------------------------------------------------------------------------
// 芯片 ID
// ---------------------------------------------------------------------------
bool Ath10kHal::
readChipIdValue(UInt32 &value)
{
    value = 0xffffffffu;
    if (!regs.attached())
        return false;
    return regs.read32(Ath10k::chipIdOffset(Ath10k::kQca6174RegisterLayout), value);
}

bool Ath10kHal::
isChipIdSentinel(UInt32 value)
{
    // 芯片未上电/未唤醒时常见的非法值
    if (value == 0xffffffffu || value == 0x00000000u || value == 0xdeadbeefu)
        return true;
    return false;
}

// ---------------------------------------------------------------------------
// M0.1c-1：CE ring 的 DMA 分配（纯主机侧）
//
// 按 kCEHostConfig[] 为每个 CE 分配非零的 src/dst ring。
// 目的是提前验证 Ath10kMac README 记录过的关键坑：
// IODMACommand 多段拼接、32 位地址约束、对齐。
// CE4 的 8192 项（64 KiB）ring 正是当年只拿到 4 KiB 段的那一个。
// ---------------------------------------------------------------------------
bool Ath10kHal::
allocateCERings()
{
    ringsAllocated     = false;
    ringsFailure       = "not-run";
    ceConfiguredCount  = 0;
    ceVerifiedCount    = 0;

    if (!regs.attached()) {
        ringsFailure = "no-bar0";
        IOLog("Ath10kHal: CE ring allocate skipped (BAR0 not mapped)\n");
        return false;
    }

    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        const auto &cfg = Ath10k::kCEHostConfig[ceId];
        if (cfg.srcEntries == 0 && cfg.dstEntries == 0)
            continue;
        ++ceConfiguredCount;

        if (cfg.srcEntries != 0) {
            if (!ceSrcRings[ceId].allocate(ceId, Ath10kCERingDirection::Source,
                                           cfg.srcEntries, nullptr)) {
                ringsFailure = ceSrcRings[ceId].allocationFailure();
                IOLog("Ath10kHal: CE%u src ring FAILED reason=%s bytes=%llu align=%llu\n",
                      ceId, ringsFailure,
                      (unsigned long long)ceSrcRings[ceId].allocationFailureRequestedBytes(),
                      (unsigned long long)ceSrcRings[ceId].allocationFailureAlignment());
                return false;
            }
            IOLog("Ath10kHal: CE%u src ok entries=%u bytes=%llu dma=0x%08x role=%s\n",
                  ceId, ceSrcRings[ceId].entries(),
                  (unsigned long long)ceSrcRings[ceId].bytes(),
                  ceSrcRings[ceId].dmaAddress32(), cfg.role);
        }

        if (cfg.dstEntries != 0) {
            if (!ceDstRings[ceId].allocate(ceId, Ath10kCERingDirection::Destination,
                                           cfg.dstEntries, nullptr)) {
                ringsFailure = ceDstRings[ceId].allocationFailure();
                IOLog("Ath10kHal: CE%u dst ring FAILED reason=%s bytes=%llu align=%llu\n",
                      ceId, ringsFailure,
                      (unsigned long long)ceDstRings[ceId].allocationFailureRequestedBytes(),
                      (unsigned long long)ceDstRings[ceId].allocationFailureAlignment());
                return false;
            }
            IOLog("Ath10kHal: CE%u dst ok entries=%u bytes=%llu dma=0x%08x role=%s\n",
                  ceId, ceDstRings[ceId].entries(),
                  (unsigned long long)ceDstRings[ceId].bytes(),
                  ceDstRings[ceId].dmaAddress32(), cfg.role);
        }
    }

    ringsAllocated = true;
    ringsFailure   = "none";
    IOLog("Ath10kHal: CE rings allocated for %u CEs\n", ceConfiguredCount);
    return true;
}

void Ath10kHal::
releaseCERings()
{
    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        ceSrcRings[ceId].release();
        ceDstRings[ceId].release();
    }
    ringsAllocated = false;
    ringsFailure   = "released";
    cePipesProgrammed = false;
}

// ---------------------------------------------------------------------------
// CE 管道编程与校验
// ---------------------------------------------------------------------------
bool Ath10kHal::
verifyCopyEnginePipe(UInt32 ceId, const Ath10k::CESnapshot &snap) const
{
    if (ceId >= Ath10k::kCECount || !snap.valid)
        return false;

    const auto &cfg = Ath10k::kCEHostConfig[ceId];
    bool ok = true;

    if (!cfg.poll) {
        ok &= (snap.hostIE & Ath10k::kCEHostInterruptMask) == 0;
        ok &= (snap.miscIE & Ath10k::kCEMiscErrorMask) == 0;
    }

    if (cfg.srcEntries != 0) {
        ok &= ceSrcRings[ceId].allocated();
        ok &= snap.srcBase == ceSrcRings[ceId].dmaAddress32();
        ok &= snap.srcSize == cfg.srcEntries;
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1DmaxMask) ==
              (cfg.srcSizeMax & Ath10k::kCECtrl1DmaxMask);
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1SrcByteSwapMask) == 0;
        ok &= snap.srcWatermark == Ath10k::watermarkValue(0, cfg.srcEntries);
    }

    if (cfg.dstEntries != 0) {
        ok &= ceDstRings[ceId].allocated();
        ok &= snap.dstBase == ceDstRings[ceId].dmaAddress32();
        ok &= snap.dstSize == cfg.dstEntries;
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1DstByteSwapMask) == 0;
        ok &= snap.dstWatermark == Ath10k::watermarkValue(0, cfg.dstEntries);
    }

    return ok;
}

bool Ath10kHal::
initOneCopyEnginePipe(UInt32 ceId, const char *stage)
{
    if (ceId >= Ath10k::kCECount)
        return false;

    const auto &cfg = Ath10k::kCEHostConfig[ceId];
    if (cfg.srcEntries == 0 && cfg.dstEntries == 0)
        return true;

    const UInt32 base = Ath10k::ceBaseAddress(ceId);
    if (cfg.srcEntries != 0) {
        if (!ceSrcRings[ceId].allocated())
            return false;
        bzero(ceSrcRings[ceId].virtualAddress(),
              static_cast<size_t>(ceSrcRings[ceId].bytes()));
        OSSynchronizeIO();
        if (!ceSrcRings[ceId].syncForDevice()) {
            IOLog("Ath10kHal: CE%u init %s ERROR src syncForDevice\n", ceId, stage);
            return false;
        }

        UInt32 ctrl1 = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECtrl1, ctrl1)) {
            IOLog("Ath10kHal: CE%u init %s ERROR src ctrl1 read\n", ceId, stage);
            return false;
        }
        ctrl1 &= ~(Ath10k::kCECtrl1DmaxMask | Ath10k::kCECtrl1SrcByteSwapMask);
        ctrl1 |= (cfg.srcSizeMax & Ath10k::kCECtrl1DmaxMask);
        if (!regs.write32(base + Ath10k::kCESrcRingBaseLo, ceSrcRings[ceId].dmaAddress32()) ||
            !regs.write32(base + Ath10k::kCESrcRingSize, cfg.srcEntries) ||
            !regs.write32(base + Ath10k::kCECtrl1, ctrl1) ||
            !regs.write32(base + Ath10k::kCESrcWatermark,
                          Ath10k::watermarkValue(0, cfg.srcEntries))) {
            IOLog("Ath10kHal: CE%u init %s ERROR src register programming\n", ceId, stage);
            return false;
        }
    }

    if (cfg.dstEntries != 0) {
        if (!ceDstRings[ceId].allocated())
            return false;
        bzero(ceDstRings[ceId].virtualAddress(),
              static_cast<size_t>(ceDstRings[ceId].bytes()));
        OSSynchronizeIO();
        if (!ceDstRings[ceId].syncForDevice()) {
            IOLog("Ath10kHal: CE%u init %s ERROR dst syncForDevice\n", ceId, stage);
            return false;
        }

        UInt32 ctrl1 = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECtrl1, ctrl1)) {
            IOLog("Ath10kHal: CE%u init %s ERROR dst ctrl1 read\n", ceId, stage);
            return false;
        }
        ctrl1 &= ~Ath10k::kCECtrl1DstByteSwapMask;
        if (!regs.write32(base + Ath10k::kCEDstRingBaseLo, ceDstRings[ceId].dmaAddress32()) ||
            !regs.write32(base + Ath10k::kCEDstRingSize, cfg.dstEntries) ||
            !regs.write32(base + Ath10k::kCECtrl1, ctrl1) ||
            !regs.write32(base + Ath10k::kCEDstWatermark,
                          Ath10k::watermarkValue(0, cfg.dstEntries))) {
            IOLog("Ath10kHal: CE%u init %s ERROR dst register programming\n", ceId, stage);
            return false;
        }
    }

    Ath10k::CESnapshot snap{};
    const bool readOk = Ath10k::readCESnapshot(regs, ceId, snap);
    const bool verified = readOk && verifyCopyEnginePipe(ceId, snap);

    IOLog("Ath10kHal: CE%u init %s readback=%s src=%08x/%u dst=%08x/%u ctrl1=%08x idx=%u/%u,%u/%u role=%s\n",
          ceId, stage, verified ? "PASS" : "FAIL",
          snap.srcBase, snap.srcSize, snap.dstBase, snap.dstSize, snap.ctrl1,
          snap.srcWriteIndex, snap.currentSrcRead,
          snap.dstWriteIndex, snap.currentDstRead, cfg.role);
    return verified;
}

bool Ath10kHal::
initCopyEnginePipes(const char *stage)
{
    ceVerifiedCount = 0;
    UInt32 configured = 0;

    IOLog("Ath10kHal: CE init_pipes begin stage=%s transfers=OFF\n", stage);
    // 首次 CE 编程前即置位；部分配置或回滚失败时也必须触发 target reset。
    cePipesMayBeActive = true;

    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        const auto &cfg = Ath10k::kCEHostConfig[ceId];
        if (cfg.srcEntries == 0 && cfg.dstEntries == 0)
            continue;
        ++configured;

        if (!initOneCopyEnginePipe(ceId, stage)) {
            IOLog("Ath10kHal: CE init_pipes FAILED stage=%s ce=%u; deinit\n", stage, ceId);
            deinitCopyEnginePipes("init-failure-cleanup");
            return false;
        }
        ++ceVerifiedCount;
    }

    cePipesProgrammed = true;
    const bool ok = (ceVerifiedCount == configured);
    if (ok)
        ++cePipeInitPassCount;

    IOLog("Ath10kHal: CE init_pipes %s stage=%s verified=%u/%u pass-count=%u\n",
          ok ? "READY" : "FAILED", stage, ceVerifiedCount, configured,
          cePipeInitPassCount);
    return ok;
}

bool Ath10kHal::
deinitOneCopyEnginePipe(UInt32 ceId)
{
    if (ceId >= Ath10k::kCECount)
        return false;

    const auto &cfg = Ath10k::kCEHostConfig[ceId];
    if (cfg.srcEntries == 0 && cfg.dstEntries == 0)
        return true;

    const UInt32 base = Ath10k::ceBaseAddress(ceId);
    bool ok = true;

    if (cfg.srcEntries != 0) {
        UInt32 ctrl1 = 0xffffffffu;
        const bool ctrlReadable = regs.read32(base + Ath10k::kCECtrl1, ctrl1);
        ok &= ctrlReadable;
        if (ctrlReadable) {
            ctrl1 &= ~Ath10k::kCECtrl1DmaxMask;
            ok &= regs.write32(base + Ath10k::kCECtrl1, ctrl1);
        } else {
            IOLog("Ath10kHal: CE%u deinit ERROR ctrl1 unreadable; skip control write\n", ceId);
        }
        ok &= regs.write32(base + Ath10k::kCESrcRingBaseLo, 0);
        ok &= regs.write32(base + Ath10k::kCESrcRingSize, 0);
        ok &= regs.write32(base + Ath10k::kCESrcWatermark, 0);
    }
    if (cfg.dstEntries != 0) {
        ok &= regs.write32(base + Ath10k::kCEDstRingBaseLo, 0);
        ok &= regs.write32(base + Ath10k::kCEDstRingSize, 0);
        ok &= regs.write32(base + Ath10k::kCEDstWatermark, 0);
    }

    Ath10k::CESnapshot snap{};
    const bool readOk = Ath10k::readCESnapshot(regs, ceId, snap);
    bool verified = ok && readOk;

    if (cfg.srcEntries != 0) {
        verified &= snap.srcBase == 0 && snap.srcSize == 0;
        verified &= (snap.ctrl1 & Ath10k::kCECtrl1DmaxMask) == 0;
        verified &= (snap.srcWatermark & Ath10k::kCEWatermarkHighMask) == 0;
    }
    if (cfg.dstEntries != 0) {
        verified &= snap.dstBase == 0 && snap.dstSize == 0;
        verified &= (snap.dstWatermark & Ath10k::kCEWatermarkHighMask) == 0;
    }
    return verified;
}

bool Ath10kHal::
deinitCopyEnginePipes(const char *stage)
{
    UInt32 verified = 0;
    UInt32 configured = 0;
    bool allOk = true;

    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        const auto &cfg = Ath10k::kCEHostConfig[ceId];
        if (cfg.srcEntries == 0 && cfg.dstEntries == 0)
            continue;
        ++configured;
        if (deinitOneCopyEnginePipe(ceId))
            ++verified;
        else
            allOk = false;
    }

    const bool ok = allOk && verified == configured;
    if (ok) {
        cePipesProgrammed = false;
        cePipesMayBeActive = false;
    }

    IOLog("Ath10kHal: CE deinit_pipes %s stage=%s verified=%u/%u\n",
          ok ? "READY" : "FAILED", stage, verified, configured);
    return ok;
}

// ---------------------------------------------------------------------------
// M0.1c-3：CE7 诊断通道
//
// 这是本项目第一次真正的 CE DMA 事务：通过 CE7 诊断窗口直接读写 target 内存。
// 移植自 Ath10kMac ce7DiagnosticRead()（3683–3944），保留其全部同步纪律：
//   - 描述符/doorbell 写入后必须 syncForDevice
//   - 每次轮询迭代都要 syncFromDevice，否则 IODMACommand 的内部 bounce
//     会让 CPU 读到过期数据（Ath10kMac 踩过的坑）
//   - 提交顺序：先挂 dst，再提交 src
// ---------------------------------------------------------------------------
bool Ath10kHal::
targetCpuToCEAddress(UInt32 targetAddress, UInt32 &ceAddress)
{
    const UInt32 coreCtrlOffset =
        Ath10k::socCoreOffset(Ath10k::kQca6174RegisterLayout, Ath10k::kCoreCtrlAddress);
    UInt32 coreCtrl = 0xffffffffu;
    if (!regs.read32(coreCtrlOffset, coreCtrl) || coreCtrl == 0xffffffffu)
        return false;

    ceDiagCoreCtrl = coreCtrl;

    const UInt32 region      = targetAddress & 0x000fffffu;
    const UInt32 window      = (coreCtrl & 0x000007ffu) << 21;
    const UInt32 upperRegion = (targetAddress >= 0x00100000u) ? 0x00100000u : 0u;
    ceAddress = window | upperRegion | region;
    return true;
}

bool Ath10kHal::
ce7DiagnosticRead(UInt32 targetAddress, void *outData, UInt32 nbytes)
{
    static constexpr UInt32 kDiagCE = 7;

    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: CE7 read rejected (diagnostic ring poisoned)\n");
        return false;
    }

    if (!outData || nbytes == 0 || nbytes > Ath10k::kCEDiagTransferLimit ||
        (targetAddress & 0x3u) != 0 || (nbytes & 0x3u) != 0) {
        IOLog("Ath10kHal: CE7 read ERROR invalid request target=0x%08x bytes=%u\n",
              targetAddress, nbytes);
        return false;
    }

    if (!cePipesProgrammed ||
        !ceSrcRings[kDiagCE].allocated() || !ceDstRings[kDiagCE].allocated() ||
        !ceDiagBounce.allocated() || ceDiagBounce.length() < nbytes) {
        IOLog("Ath10kHal: CE7 read ERROR rings/bounce not ready\n");
        return false;
    }

    Ath10k::CESnapshot before{};
    if (!Ath10k::readCESnapshot(regs, kDiagCE, before) ||
        !verifyCopyEnginePipe(kDiagCE, before)) {
        IOLog("Ath10kHal: CE7 read ERROR pipe readback invalid\n");
        return false;
    }

    const UInt32 srcEntries = Ath10k::kCEHostConfig[kDiagCE].srcEntries;
    const UInt32 dstEntries = Ath10k::kCEHostConfig[kDiagCE].dstEntries;
    if (before.srcWriteIndex >= srcEntries || before.currentSrcRead >= srcEntries ||
        before.dstWriteIndex >= dstEntries || before.currentDstRead >= dstEntries ||
        before.srcWriteIndex != before.currentSrcRead ||
        before.dstWriteIndex != before.currentDstRead) {
        IOLog("Ath10kHal: CE7 read ERROR rings not idle src=%u/%u dst=%u/%u\n",
              before.srcWriteIndex, before.currentSrcRead,
              before.dstWriteIndex, before.currentDstRead);
        return false;
    }

    UInt32 ceAddress = 0xffffffffu;
    if (!targetCpuToCEAddress(targetAddress, ceAddress)) {
        IOLog("Ath10kHal: CE7 read ERROR address conversion target=0x%08x\n", targetAddress);
        return false;
    }

    bzero(ceDiagBounce.virtualAddress(), static_cast<size_t>(nbytes));

    auto *srcRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kDiagCE].virtualAddress());
    auto *dstRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kDiagCE].virtualAddress());

    const UInt32 srcSlot = before.srcWriteIndex;
    const UInt32 dstSlot = before.dstWriteIndex;
    const UInt32 srcNext = Ath10k::ceRingNext(srcSlot, srcEntries);
    const UInt32 dstNext = Ath10k::ceRingNext(dstSlot, dstEntries);

    auto *srcDesc = &srcRing[srcSlot];
    auto *dstDesc = &dstRing[dstSlot];

    bzero(srcDesc, sizeof(*srcDesc));
    bzero(dstDesc, sizeof(*dstDesc));

    // 与 Linux ath10k_pci_diag_read_mem() 同序：先挂主机目的缓冲，再提交源描述符
    dstDesc->address = static_cast<UInt32>(ceDiagBounce.dmaAddress());
    dstDesc->nbytes  = 0;
    dstDesc->flags   = 0;

    srcDesc->address = ceAddress;
    srcDesc->nbytes  = static_cast<UInt16>(nbytes);
    srcDesc->flags   = 0;
    OSSynchronizeIO();

    if (!ceDiagBounce.syncForDevice() || !ceDstRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 read ERROR syncForDevice before submit\n");
        return false;
    }

    const UInt32 base = Ath10k::ceBaseAddress(kDiagCE);
    IOLog("Ath10kHal: CE7 READ begin target=0x%08x ce=0x%08x bytes=%u core-ctrl=0x%08x bounce=0x%08x\n",
          targetAddress, ceAddress, nbytes, ceDiagCoreCtrl,
          static_cast<UInt32>(ceDiagBounce.dmaAddress()));

    // A failed MMIO write may still have reached the device; from this point
    // onward no CE7 descriptor/bounce reuse is safe unless the whole transfer
    // and descriptor cleanup are positively confirmed.
    ceDiagPoisoned = true;
    if (!regs.write32(base + Ath10k::kCEDstWriteIndex, dstNext)) {
        IOLog("Ath10kHal: CE7 read ERROR cannot post destination index\n");
        return false;
    }
    OSSynchronizeIO();
    UInt32 dstIdxReadback = 0xffffffffu;
    if (!regs.read32(base + Ath10k::kCEDstWriteIndex, dstIdxReadback) ||
        dstIdxReadback != dstNext) {
        IOLog("Ath10kHal: CE7 read ERROR dst write-index readback=%u expected=%u\n",
              dstIdxReadback, dstNext);
        return false;
    }

    // 目的已挂好后才发布源描述符
    if (!ceSrcRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 read ERROR src ring syncForDevice\n");
        return false;
    }

    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, srcNext)) {
        IOLog("Ath10kHal: CE7 read ERROR cannot submit source index\n");
        return false;
    }
    OSSynchronizeIO();

    UInt32 srcIdxReadback = 0xffffffffu;
    if (!regs.read32(base + Ath10k::kCESrcWriteIndex, srcIdxReadback) ||
        srcIdxReadback != srcNext) {
        IOLog("Ath10kHal: CE7 read ERROR src write-index did not latch\n");
        return false;
    }

    // 轮询完成
    bool sourceDone = false;
    bool destinationDone = false;
    UInt16 completedBytes = 0;
    UInt32 waitedUs = 0;
    UInt32 srcRead = 0xffffffffu;
    UInt32 dstRead = 0xffffffffu;

    for (;;) {
        OSSynchronizeIO();

        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead) ||
            !regs.read32(base + Ath10k::kCECurrentDstRead, dstRead)) {
            IOLog("Ath10kHal: CE7 read ERROR cannot poll read indices\n");
            return false;
        }

        // 每次迭代都必须把设备写回的数据同步进 CPU 视图
        if (!ceDstRings[kDiagCE].syncFromDevice()) {
            IOLog("Ath10kHal: CE7 read ERROR dst ring syncFromDevice\n");
            return false;
        }

        completedBytes  = dstDesc->nbytes;
        sourceDone      = ((srcRead & (srcEntries - 1u)) == srcNext);
        destinationDone = (completedBytes != 0);

        if (sourceDone && destinationDone)
            break;
        if (waitedUs >= Ath10k::kCEDiagAccessTimeoutUs)
            break;

        IODelay(Ath10k::kCEDiagAccessWaitUs);
        waitedUs += Ath10k::kCEDiagAccessWaitUs;
    }

    if (!sourceDone || !destinationDone) {
        IOLog("Ath10kHal: CE7 read TIMEOUT target=0x%08x waited=%u us src-w=%u src-r=%u dst-r=%u completed=%u\n",
              targetAddress, waitedUs, srcNext, srcRead, dstRead, completedBytes);
        return false;
    }

    if (completedBytes != nbytes ||
        dstDesc->address != static_cast<UInt32>(ceDiagBounce.dmaAddress())) {
        IOLog("Ath10kHal: CE7 read ERROR completion mismatch completed=%u expected=%u\n",
              completedBytes, nbytes);
        return false;
    }

    if (!ceDiagBounce.syncFromDevice()) {
        IOLog("Ath10kHal: CE7 read ERROR bounce syncFromDevice\n");
        return false;
    }

    bcopy(ceDiagBounce.virtualAddress(), outData, static_cast<size_t>(nbytes));

    // 清掉描述符完成元数据并重新发布，保证双描述符 ring 绕回时状态确定
    srcDesc->nbytes = 0;
    dstDesc->nbytes = 0;
    OSSynchronizeIO();
    if (!ceSrcRings[kDiagCE].syncForDevice() || !ceDstRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 read ERROR descriptor cleanup sync\n");
        return false;
    }

    ceDiagPoisoned = false;
    ++ceDiagTransactions;

    UInt32 value = 0;
    if (nbytes >= sizeof(UInt32))
        bcopy(outData, &value, sizeof(value));

    IOLog("Ath10kHal: CE7 READ ok target=0x%08x ce=0x%08x bytes=%u value0=0x%08x waited=%u us\n",
          targetAddress, ceAddress, completedBytes, value, waitedUs);
    return true;
}

bool Ath10kHal::
runCE7DiagnosticRead()
{
    ceDiagOk = false;
    ceDiagPCIeStateAddress  = 0xffffffffu;
    ceDiagPipeCfgAddress    = 0xffffffffu;
    ceDiagServiceMapAddress = 0xffffffffu;
    ceDiagConfigFlags       = 0xffffffffu;

    if (!warmResetDone || !cePipesProgrammed) {
        IOLog("Ath10kHal: CE7 discovery ERROR warm reset/pipes not ready\n");
        return false;
    }

    // 复用一个 2048 字节 bounce 缓冲（对齐 4）
    if (!ceDiagBounce.allocate(Ath10k::kCEDiagTransferLimit, 4, nullptr)) {
        IOLog("Ath10kHal: CE7 discovery ERROR bounce alloc failed reason=%s\n",
              ceDiagBounce.allocationFailure());
        return false;
    }

    IOLog("Ath10kHal: CE7 discovery begin hi-interconnect=0x%08x timeout=%u us\n",
          Ath10k::kHostInterestInterconnectAddress, Ath10k::kCEDiagAccessTimeoutUs);

    // 1) hi_interconnect_state → pcie_state 地址
    if (!ce7DiagnosticRead(Ath10k::kHostInterestInterconnectAddress,
                           &ceDiagPCIeStateAddress, sizeof(UInt32))) {
        IOLog("Ath10kHal: CE7 discovery ERROR hi_interconnect_state read failed\n");
        return false;
    }
    if (ceDiagPCIeStateAddress == 0 || ceDiagPCIeStateAddress == 0xffffffffu) {
        IOLog("Ath10kHal: CE7 discovery ERROR invalid pcie_state=0x%08x\n",
              ceDiagPCIeStateAddress);
        return false;
    }

    // 2) pipe_cfg 地址
    if (!ce7DiagnosticRead(ceDiagPCIeStateAddress + Ath10k::kPCIeStatePipeCfgOffset,
                           &ceDiagPipeCfgAddress, sizeof(UInt32)) ||
        ceDiagPipeCfgAddress == 0 || ceDiagPipeCfgAddress == 0xffffffffu) {
        IOLog("Ath10kHal: CE7 discovery ERROR pipe_cfg addr=0x%08x\n", ceDiagPipeCfgAddress);
        return false;
    }

    // 3) svc_to_pipe_map 地址
    if (!ce7DiagnosticRead(ceDiagPCIeStateAddress + Ath10k::kPCIeStateServiceMapOffset,
                           &ceDiagServiceMapAddress, sizeof(UInt32)) ||
        ceDiagServiceMapAddress == 0 || ceDiagServiceMapAddress == 0xffffffffu) {
        IOLog("Ath10kHal: CE7 discovery ERROR svc_map addr=0x%08x\n", ceDiagServiceMapAddress);
        return false;
    }

    // 4) config_flags
    if (!ce7DiagnosticRead(ceDiagPCIeStateAddress + Ath10k::kPCIeStateConfigFlagsOffset,
                           &ceDiagConfigFlags, sizeof(UInt32))) {
        IOLog("Ath10kHal: CE7 discovery ERROR config_flags read failed\n");
        return false;
    }

    ceDiagOk = true;
    IOLog("Ath10kHal: CE7 discovery READY transactions=%u pcie-state=0x%08x pipe-cfg=0x%08x svc-map=0x%08x flags=0x%08x\n",
          ceDiagTransactions, ceDiagPCIeStateAddress, ceDiagPipeCfgAddress,
          ceDiagServiceMapAddress, ceDiagConfigFlags);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-4：CE7 写通道
//
// 与读对称：src 描述符指向主机 bounce 缓冲，dst 指向 target CE 地址。
// 顺序仍是「先挂 dst，再提交 src」，且 CPU 写完 bounce 必须先 syncForDevice。
// ---------------------------------------------------------------------------
bool Ath10kHal::
ce7DiagnosticWrite(UInt32 targetAddress, const void *data, UInt32 nbytes)
{
    static constexpr UInt32 kDiagCE = 7;

    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: CE7 write rejected (diagnostic ring poisoned)\n");
        return false;
    }

    if (!data || nbytes == 0 || nbytes > Ath10k::kCEDiagTransferLimit ||
        (targetAddress & 0x3u) != 0 || (nbytes & 0x3u) != 0) {
        IOLog("Ath10kHal: CE7 write ERROR invalid request target=0x%08x bytes=%u\n",
              targetAddress, nbytes);
        return false;
    }

    if (!cePipesProgrammed ||
        !ceSrcRings[kDiagCE].allocated() || !ceDstRings[kDiagCE].allocated() ||
        !ceDiagBounce.allocated() || ceDiagBounce.length() < nbytes) {
        IOLog("Ath10kHal: CE7 write ERROR rings/bounce not ready\n");
        return false;
    }

    Ath10k::CESnapshot before{};
    if (!Ath10k::readCESnapshot(regs, kDiagCE, before) ||
        !verifyCopyEnginePipe(kDiagCE, before)) {
        IOLog("Ath10kHal: CE7 write ERROR pipe readback invalid\n");
        return false;
    }

    const UInt32 srcEntries = Ath10k::kCEHostConfig[kDiagCE].srcEntries;
    const UInt32 dstEntries = Ath10k::kCEHostConfig[kDiagCE].dstEntries;
    if (before.srcWriteIndex >= srcEntries || before.currentSrcRead >= srcEntries ||
        before.dstWriteIndex >= dstEntries || before.currentDstRead >= dstEntries ||
        before.srcWriteIndex != before.currentSrcRead ||
        before.dstWriteIndex != before.currentDstRead) {
        IOLog("Ath10kHal: CE7 write ERROR rings not idle\n");
        return false;
    }

    UInt32 ceAddress = 0xffffffffu;
    if (!targetCpuToCEAddress(targetAddress, ceAddress)) {
        IOLog("Ath10kHal: CE7 write ERROR address conversion target=0x%08x\n", targetAddress);
        return false;
    }

    // 数据进 bounce，并立即发布给设备
    bcopy(data, ceDiagBounce.virtualAddress(), static_cast<size_t>(nbytes));
    OSSynchronizeIO();
    if (!ceDiagBounce.syncForDevice()) {
        IOLog("Ath10kHal: CE7 write ERROR bounce syncForDevice\n");
        return false;
    }

    auto *srcRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kDiagCE].virtualAddress());
    auto *dstRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kDiagCE].virtualAddress());

    const UInt32 srcSlot = before.srcWriteIndex;
    const UInt32 dstSlot = before.dstWriteIndex;
    const UInt32 srcNext = Ath10k::ceRingNext(srcSlot, srcEntries);
    const UInt32 dstNext = Ath10k::ceRingNext(dstSlot, dstEntries);

    auto *srcDesc = &srcRing[srcSlot];
    auto *dstDesc = &dstRing[dstSlot];
    bzero(srcDesc, sizeof(*srcDesc));
    bzero(dstDesc, sizeof(*dstDesc));

    // Linux ath10k_pci_diag_write_mem()：先挂 target 目的，再发主机源
    dstDesc->address = ceAddress;
    dstDesc->nbytes  = 0;
    dstDesc->flags   = 0;

    srcDesc->address = static_cast<UInt32>(ceDiagBounce.dmaAddress());
    srcDesc->nbytes  = static_cast<UInt16>(nbytes);
    srcDesc->flags   = 0;
    OSSynchronizeIO();

    if (!ceDstRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 write ERROR dst ring syncForDevice\n");
        return false;
    }

    const UInt32 base = Ath10k::ceBaseAddress(kDiagCE);
    UInt32 value0 = 0;
    if (nbytes >= sizeof(UInt32))
        bcopy(data, &value0, sizeof(value0));
    IOLog("Ath10kHal: CE7 WRITE begin target=0x%08x ce=0x%08x bytes=%u value0=0x%08x\n",
          targetAddress, ceAddress, nbytes, value0);

    // A failed MMIO write may still have reached the device; from this point
    // onward no CE7 descriptor/bounce reuse is safe unless the whole transfer
    // and descriptor cleanup are positively confirmed.
    ceDiagPoisoned = true;
    if (!regs.write32(base + Ath10k::kCEDstWriteIndex, dstNext)) {
        IOLog("Ath10kHal: CE7 write ERROR cannot post destination index\n");
        return false;
    }
    OSSynchronizeIO();
    UInt32 dstIdxReadback = 0xffffffffu;
    if (!regs.read32(base + Ath10k::kCEDstWriteIndex, dstIdxReadback) ||
        dstIdxReadback != dstNext) {
        IOLog("Ath10kHal: CE7 write ERROR dst write-index readback=%u expected=%u\n",
              dstIdxReadback, dstNext);
        return false;
    }

    if (!ceSrcRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 write ERROR src ring syncForDevice\n");
        return false;
    }

    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, srcNext)) {
        IOLog("Ath10kHal: CE7 write ERROR cannot submit source index\n");
        return false;
    }
    OSSynchronizeIO();

    UInt32 srcIdxReadback = 0xffffffffu;
    if (!regs.read32(base + Ath10k::kCESrcWriteIndex, srcIdxReadback) ||
        srcIdxReadback != srcNext) {
        IOLog("Ath10kHal: CE7 write ERROR src write-index did not latch\n");
        return false;
    }

    bool sourceDone = false;
    bool destinationDone = false;
    UInt16 completedBytes = 0;
    UInt32 waitedUs = 0;
    UInt32 srcRead = 0xffffffffu;
    UInt32 dstRead = 0xffffffffu;

    for (;;) {
        OSSynchronizeIO();
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead) ||
            !regs.read32(base + Ath10k::kCECurrentDstRead, dstRead)) {
            IOLog("Ath10kHal: CE7 write ERROR cannot poll read indices\n");
            return false;
        }
        if (!ceDstRings[kDiagCE].syncFromDevice()) {
            IOLog("Ath10kHal: CE7 write ERROR dst ring syncFromDevice\n");
            return false;
        }
        completedBytes  = dstDesc->nbytes;
        sourceDone      = ((srcRead & (srcEntries - 1u)) == srcNext);
        destinationDone = (completedBytes != 0);

        if (sourceDone && destinationDone)
            break;
        if (waitedUs >= Ath10k::kCEDiagAccessTimeoutUs)
            break;

        IODelay(Ath10k::kCEDiagAccessWaitUs);
        waitedUs += Ath10k::kCEDiagAccessWaitUs;
    }

    if (!sourceDone || !destinationDone) {
        IOLog("Ath10kHal: CE7 write TIMEOUT target=0x%08x waited=%u us src-r=%u dst-r=%u completed=%u\n",
              targetAddress, waitedUs, srcRead, dstRead, completedBytes);
        return false;
    }

    if (completedBytes != nbytes || dstDesc->address != ceAddress) {
        IOLog("Ath10kHal: CE7 write ERROR completion mismatch completed=%u expected=%u dst-addr=0x%08x expected=0x%08x\n",
              completedBytes, nbytes, dstDesc->address, ceAddress);
        return false;
    }

    srcDesc->nbytes = 0;
    dstDesc->nbytes = 0;
    OSSynchronizeIO();
    if (!ceSrcRings[kDiagCE].syncForDevice() || !ceDstRings[kDiagCE].syncForDevice()) {
        IOLog("Ath10kHal: CE7 write ERROR descriptor cleanup sync\n");
        return false;
    }

    ceDiagPoisoned = false;
    ++ceDiagTransactions;
    IOLog("Ath10kHal: CE7 WRITE ok target=0x%08x ce=0x%08x bytes=%u waited=%u us\n",
          targetAddress, ceAddress, completedBytes, waitedUs);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-4：init_config 持久写入
//
// 移植自 Ath10kMac runCE7InitConfigPersistentTest()（4266–4578）。要点：
//   - 先用 no-op 写/回读证明 target 写通道可用（不改语义，无需回滚）
//   - 写前快照全部区域
//   - 每个区域写完立即回读校验，任一失败即停
//   - early_alloc 必须带 magic 0x6d8a 与真实 bank 数，否则 target 会拒绝
// ---------------------------------------------------------------------------
bool Ath10kHal::
runCE7InitConfig()
{
    initConfigOk = false;
    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: init_config BLOCKED (CE7 diagnostic ring poisoned)\n");
        return false;
    }

    initConfigOrigFlags = initConfigNewFlags = 0xffffffffu;
    initConfigOrigEarlyAlloc = initConfigNewEarlyAlloc = 0xffffffffu;
    initConfigOrigFlag2 = initConfigNewFlag2 = 0xffffffffu;
    initConfigBanks = 0;

    if (!ceDiagOk || !cePipesProgrammed || !ceDiagBounce.allocated() ||
        ceDiagPCIeStateAddress == 0 || ceDiagPCIeStateAddress == 0xffffffffu ||
        ceDiagPipeCfgAddress == 0 || ceDiagPipeCfgAddress == 0xffffffffu ||
        ceDiagServiceMapAddress == 0 || ceDiagServiceMapAddress == 0xffffffffu) {
        IOLog("Ath10kHal: init_config ERROR discovery/pipes/bounce not ready\n");
        return false;
    }

    initConfigBanks = Ath10k::targetIRAMBanks(pciDeviceId, chipRevision);
    if (initConfigBanks == 0) {
        IOLog("Ath10kHal: init_config ERROR unknown IRAM banks device=%04x rev=%u\n",
              pciDeviceId, chipRevision);
        return false;
    }

    const UInt32 configFlagsAddress =
        ceDiagPCIeStateAddress + Ath10k::kPCIeStateConfigFlagsOffset;

    IOLog("Ath10kHal: init_config begin pipe-cfg=0x%08x(%u) svc-map=0x%08x(%u) banks=%u\n",
          ceDiagPipeCfgAddress, Ath10k::kQCA6174TargetCEConfigBytes,
          ceDiagServiceMapAddress, Ath10k::kQCA6174ServiceMapBytes,
          initConfigBanks);

    // 1) no-op 写/回读：证明 target 写通道可用
    if (!ce7DiagnosticRead(configFlagsAddress, &initConfigOrigFlags, sizeof(UInt32))) {
        IOLog("Ath10kHal: init_config ERROR snapshot config_flags\n");
        return false;
    }
    if (!ce7DiagnosticWrite(configFlagsAddress, &initConfigOrigFlags, sizeof(UInt32))) {
        IOLog("Ath10kHal: init_config ERROR no-op write\n");
        return false;
    }
    UInt32 noOp = 0xffffffffu;
    if (!ce7DiagnosticRead(configFlagsAddress, &noOp, sizeof(UInt32)) ||
        noOp != initConfigOrigFlags) {
        IOLog("Ath10kHal: init_config ERROR no-op readback=0x%08x expected=0x%08x\n",
              noOp, initConfigOrigFlags);
        return false;
    }
    IOLog("Ath10kHal: init_config no-op WRITE PASS config-flags=0x%08x\n", initConfigOrigFlags);

    // 2) 快照其余区域
    if (!ce7DiagnosticRead(Ath10k::kHostInterestEarlyAllocAddress,
                           &initConfigOrigEarlyAlloc, sizeof(UInt32)) ||
        !ce7DiagnosticRead(Ath10k::kHostInterestOptionFlag2Address,
                           &initConfigOrigFlag2, sizeof(UInt32))) {
        IOLog("Ath10kHal: init_config ERROR snapshot HI words\n");
        return false;
    }

    // 3) 计算应用值
    initConfigNewFlags = initConfigOrigFlags & ~Ath10k::kPCIeConfigFlagEnableL1;
    initConfigNewEarlyAlloc = initConfigOrigEarlyAlloc |
        ((Ath10k::kHIEarlyAllocMagic << Ath10k::kHIEarlyAllocMagicShift) &
         Ath10k::kHIEarlyAllocMagicMask) |
        ((initConfigBanks << Ath10k::kHIEarlyAllocIRAMBanksShift) &
         Ath10k::kHIEarlyAllocIRAMBanksMask);
    initConfigNewFlag2 = initConfigOrigFlag2 | Ath10k::kHIOptionEarlyCfgDone;

    IOLog("Ath10kHal: init_config values flags 0x%08x->0x%08x early-alloc 0x%08x->0x%08x flag2 0x%08x->0x%08x\n",
          initConfigOrigFlags, initConfigNewFlags,
          initConfigOrigEarlyAlloc, initConfigNewEarlyAlloc,
          initConfigOrigFlag2, initConfigNewFlag2);

    // 4) pipe_cfg（168 B）+ 回读
    if (!ce7DiagnosticWrite(ceDiagPipeCfgAddress, Ath10k::kQCA6174TargetCEConfig,
                            Ath10k::kQCA6174TargetCEConfigBytes)) {
        IOLog("Ath10kHal: init_config ERROR write pipe_cfg\n");
        return false;
    }
    {
        UInt8 verify[Ath10k::kQCA6174TargetCEConfigBytes];
        bzero(verify, sizeof(verify));
        if (!ce7DiagnosticRead(ceDiagPipeCfgAddress, verify,
                               Ath10k::kQCA6174TargetCEConfigBytes) ||
            bcmp(verify, Ath10k::kQCA6174TargetCEConfig,
                 Ath10k::kQCA6174TargetCEConfigBytes) != 0) {
            IOLog("Ath10kHal: init_config ERROR pipe_cfg readback mismatch\n");
            return false;
        }
    }
    IOLog("Ath10kHal: init_config pipe_cfg readback PASS (%u pipes)\n",
          Ath10k::kQCA6174TargetCEConfigCount);

    // 5) svc_map（204 B）+ 回读
    if (!ce7DiagnosticWrite(ceDiagServiceMapAddress, Ath10k::kQCA6174ServiceMap,
                            Ath10k::kQCA6174ServiceMapBytes)) {
        IOLog("Ath10kHal: init_config ERROR write svc_map\n");
        return false;
    }
    {
        UInt8 verify[Ath10k::kQCA6174ServiceMapBytes];
        bzero(verify, sizeof(verify));
        if (!ce7DiagnosticRead(ceDiagServiceMapAddress, verify,
                               Ath10k::kQCA6174ServiceMapBytes) ||
            bcmp(verify, Ath10k::kQCA6174ServiceMap,
                 Ath10k::kQCA6174ServiceMapBytes) != 0) {
            IOLog("Ath10kHal: init_config ERROR svc_map readback mismatch\n");
            return false;
        }
    }
    IOLog("Ath10kHal: init_config svc_map readback PASS (%u entries)\n",
          Ath10k::kQCA6174ServiceMapCount);

    // 6) config_flags / early_alloc / option_flag2
    const UInt32 earlyAlloc = initConfigNewEarlyAlloc;
    const UInt32 flag2      = initConfigNewFlag2;
    const UInt32 flags      = initConfigNewFlags;

    if (!ce7DiagnosticWrite(configFlagsAddress, &flags, sizeof(UInt32))) {
        IOLog("Ath10kHal: init_config ERROR write config_flags\n");
        return false;
    }
    if (!ce7DiagnosticWrite(Ath10k::kHostInterestEarlyAllocAddress, &earlyAlloc, sizeof(UInt32)) ||
        !ce7DiagnosticWrite(Ath10k::kHostInterestOptionFlag2Address, &flag2, sizeof(UInt32))) {
        IOLog("Ath10kHal: init_config ERROR write HI words\n");
        return false;
    }

    // 7) 终检
    UInt32 rbFlags = 0xffffffffu, rbEarly = 0xffffffffu, rbFlag2 = 0xffffffffu;
    if (!ce7DiagnosticRead(configFlagsAddress, &rbFlags, sizeof(UInt32)) ||
        !ce7DiagnosticRead(Ath10k::kHostInterestEarlyAllocAddress, &rbEarly, sizeof(UInt32)) ||
        !ce7DiagnosticRead(Ath10k::kHostInterestOptionFlag2Address, &rbFlag2, sizeof(UInt32)) ||
        rbFlags != flags || rbEarly != earlyAlloc || rbFlag2 != flag2) {
        IOLog("Ath10kHal: init_config ERROR final readback flags=0x%08x/0x%08x early=0x%08x/0x%08x flag2=0x%08x/0x%08x\n",
              rbFlags, flags, rbEarly, earlyAlloc, rbFlag2, flag2);
        return false;
    }

    initConfigOk = true;
    IOLog("Ath10kHal: init_config READY flags=0x%08x early-alloc=0x%08x flag2=0x%08x transactions=%u\n",
          rbFlags, rbEarly, rbFlag2, ceDiagTransactions);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-5：CPU 唤醒与 BMI 传输
//
// 移植自 Ath10kMac wakeTargetCPUForBMI(4581) / bmiExchange(4651) /
// runBMIGetTargetInfoTest(5128)。核心不变量：
//   「提交过 DMA 但完成状态未知」= 污染，禁止重试，只能复位。
// ---------------------------------------------------------------------------
bool Ath10kHal::
wakeTargetCPUForBMI()
{
    cpuWoken = false;
    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: wake CPU BLOCKED (CE7 diagnostic ring poisoned)\n");
        return false;
    }

    coreCtrlBeforeWake = coreCtrlAfterWake = 0xffffffffu;

    const UInt32 addr = Ath10k::socCoreOffset(Ath10k::kQca6174RegisterLayout,
                                             Ath10k::kCoreCtrlAddress);
    if (!regs.read32(addr, coreCtrlBeforeWake)) {
        IOLog("Ath10kHal: wake CPU ERROR cannot read CORE_CTRL\n");
        return false;
    }

    const UInt32 requested = coreCtrlBeforeWake | Ath10k::kCoreCtrlCPUIntrMask;
    if (!regs.write32(addr, requested)) {
        IOLog("Ath10kHal: wake CPU ERROR cannot write CORE_CTRL\n");
        return false;
    }

    // 触发器可能自清，回读仅用于记录
    regs.read32(addr, coreCtrlAfterWake);

    cpuWoken = true;
    IOLog("Ath10kHal: wake CPU ok CORE_CTRL 0x%08x -> 0x%08x (mask 0x%08x, readback 0x%08x)\n",
          coreCtrlBeforeWake, requested, Ath10k::kCoreCtrlCPUIntrMask, coreCtrlAfterWake);
    return true;
}

bool Ath10kHal::
validateBMIPipeStructure(UInt32 ceId, const Ath10k::CESnapshot &snap) const
{
    if (ceId >= Ath10k::kCECount || !snap.valid)
        return false;

    const auto &cfg = Ath10k::kCEHostConfig[ceId];
    bool ok = true;

    if (cfg.srcEntries != 0) {
        ok &= snap.srcBase == ceSrcRings[ceId].dmaAddress32();
        ok &= snap.srcSize == cfg.srcEntries;
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1DmaxMask) ==
              (cfg.srcSizeMax & Ath10k::kCECtrl1DmaxMask);
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1SrcByteSwapMask) == 0;
    }
    if (cfg.dstEntries != 0) {
        ok &= snap.dstBase == ceDstRings[ceId].dmaAddress32();
        ok &= snap.dstSize == cfg.dstEntries;
        ok &= (snap.ctrl1 & Ath10k::kCECtrl1DstByteSwapMask) == 0;
    }
    return ok;
}

bool Ath10kHal::
bmiExchange(const void *request, UInt32 requestLength,
            void *response, UInt32 responseLength)
{
    static constexpr UInt32 kTxCE = Ath10k::kBMICENumToTarget; // CE0
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;   // CE1

    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: BMI BLOCKED (CE7 diagnostic ring poisoned)\n");
        return false;
    }


    if (!request || requestLength == 0 || !response || responseLength == 0 ||
        requestLength > Ath10k::kBMIMaxDataSize ||
        responseLength > Ath10k::kBMIResponseBufferSize) {
        IOLog("Ath10kHal: BMI ERROR invalid request/response sizes req=%u resp=%u\n",
              requestLength, responseLength);
        return false;
    }
    if (!cePipesProgrammed || !cpuWoken) {
        IOLog("Ath10kHal: BMI ERROR pipes/cpu not ready\n");
        return false;
    }
    if (bmiTransferUncertain || bmiTimedOut) {
        IOLog("Ath10kHal: BMI refused: transfer state uncertain; reset required\n");
        return false;
    }

    if (requestLength > Ath10k::kBMIResponseBufferSize) {
        IOLog("Ath10kHal: BMI ERROR request %u exceeds buffer %u\n",
              requestLength, Ath10k::kBMIResponseBufferSize);
        return false;
    }

    if (!bmiRequestBuffer.allocated() &&
        !bmiRequestBuffer.allocate(Ath10k::kBMIResponseBufferSize, 4, nullptr)) {
        IOLog("Ath10kHal: BMI ERROR request buffer alloc reason=%s\n",
              bmiRequestBuffer.allocationFailure());
        return false;
    }
    if (!bmiResponseBuffer.allocated() &&
        !bmiResponseBuffer.allocate(Ath10k::kBMIResponseBufferSize, 4, nullptr)) {
        IOLog("Ath10kHal: BMI ERROR response buffer alloc reason=%s\n",
              bmiResponseBuffer.allocationFailure());
        return false;
    }

    // 结构 + 空闲校验
    Ath10k::CESnapshot txSnap{}, rxSnap{};
    if (!Ath10k::readCESnapshot(regs, kTxCE, txSnap) ||
        !validateBMIPipeStructure(kTxCE, txSnap) ||
        !Ath10k::readCESnapshot(regs, kRxCE, rxSnap) ||
        !validateBMIPipeStructure(kRxCE, rxSnap)) {
        IOLog("Ath10kHal: BMI ERROR pipe structure invalid\n");
        return false;
    }

    const UInt32 txEntries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    const UInt32 rxEntries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (txSnap.srcWriteIndex != txSnap.currentSrcRead ||
        rxSnap.dstWriteIndex != rxSnap.currentDstRead) {
        IOLog("Ath10kHal: BMI ERROR rings busy tx=%u/%u rx=%u/%u\n",
              txSnap.srcWriteIndex, txSnap.currentSrcRead,
              rxSnap.dstWriteIndex, rxSnap.currentDstRead);
        return false;
    }

    bcopy(request, bmiRequestBuffer.virtualAddress(), requestLength);
    bzero(bmiResponseBuffer.virtualAddress(),
          static_cast<size_t>(bmiResponseBuffer.length()));
    OSSynchronizeIO();
    if (!bmiRequestBuffer.syncForDevice() || !bmiResponseBuffer.syncForDevice()) {
        IOLog("Ath10kHal: BMI ERROR buffer syncForDevice\n");
        return false;
    }

    auto *txRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    auto *rxRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());

    const UInt32 txNext = Ath10k::ceRingNext(txSnap.srcWriteIndex, txEntries);
    const UInt32 rxNext = Ath10k::ceRingNext(rxSnap.dstWriteIndex, rxEntries);

    auto *txDesc = &txRing[txSnap.srcWriteIndex];
    auto *rxDesc = &rxRing[rxSnap.dstWriteIndex];
    bzero(txDesc, sizeof(*txDesc));
    bzero(rxDesc, sizeof(*rxDesc));

    const UInt32 txBase = Ath10k::ceBaseAddress(kTxCE);
    const UInt32 rxBase = Ath10k::ceBaseAddress(kRxCE);

    // ---- 1) 先挂 RX（CE1 目的）----
    rxDesc->address = static_cast<UInt32>(bmiResponseBuffer.dmaAddress());
    rxDesc->nbytes  = 0;
    rxDesc->flags   = 0;
    OSSynchronizeIO();

    if (!ceDstRings[kRxCE].syncForDevice()) {
        IOLog("Ath10kHal: BMI ERROR rx ring syncForDevice\n");
        return false;
    }
    // RX index publication transfers the response buffer to the target.
    // Every subsequent failure retains BMI DMA ownership until reset.
    bmiTransferUncertain = true;
    if (!regs.write32(rxBase + Ath10k::kCEDstWriteIndex, rxNext)) {
        IOLog("Ath10kHal: BMI ERROR cannot post rx index\n");
        return false;
    }
    OSSynchronizeIO();
    {
        UInt32 rb = 0xffffffffu;
        if (!regs.read32(rxBase + Ath10k::kCEDstWriteIndex, rb) || rb != rxNext) {
            IOLog("Ath10kHal: BMI ERROR rx index readback=%u expected=%u\n", rb, rxNext);
            return false;
        }
    }

    // ---- 2) 再提交 TX（CE0 源）----
    txDesc->address = static_cast<UInt32>(bmiRequestBuffer.dmaAddress());
    txDesc->nbytes  = static_cast<UInt16>(requestLength);
    txDesc->flags   = Ath10k::kQCA6174CEDescriptorMetadataAnonymous;
    OSSynchronizeIO();

    if (!ceSrcRings[kTxCE].syncForDevice()) {
        IOLog("Ath10kHal: BMI ERROR tx ring syncForDevice\n");
        return false;
    }

    // RX is already target-owned; TX publication adds a second DMA owner.
    if (!regs.write32(txBase + Ath10k::kCESrcWriteIndex, txNext)) {
        IOLog("Ath10kHal: BMI ERROR cannot submit tx index; DMA UNCERTAIN\n");
        return false;
    }
    OSSynchronizeIO();
    {
        UInt32 sb = 0xffffffffu;
        if (!regs.read32(txBase + Ath10k::kCESrcWriteIndex, sb) || sb != txNext) {
            IOLog("Ath10kHal: BMI ERROR tx index did not latch; DMA UNCERTAIN\n");
            return false;
        }
    }

    // ---- 3) 轮询完成 ----
    UInt32 waitedUs = 0;
    bool txDone = false;
    bool rxDone = false;
    UInt16 completedBytes = 0;
    UInt32 srcRead = 0xffffffffu;
    UInt32 dstRead = 0xffffffffu;

    for (;;) {
        OSSynchronizeIO();
        if (!regs.read32(txBase + Ath10k::kCECurrentSrcRead, srcRead) ||
            !regs.read32(rxBase + Ath10k::kCECurrentDstRead, dstRead)) {
            IOLog("Ath10kHal: BMI ERROR cannot poll indices; DMA UNCERTAIN\n");
            return false;
        }

        if (!ceDstRings[kRxCE].syncFromDevice()) {
            IOLog("Ath10kHal: BMI ERROR rx ring syncFromDevice; DMA UNCERTAIN\n");
            return false;
        }

        // 只看描述符 nbytes 判 rx 完成（对齐 Ath10kMac，避免 CURRENT_DST_READ 假阴性）
        txDone = ((srcRead & (txEntries - 1u)) == txNext);
        completedBytes = rxDesc->nbytes;
        rxDone = (completedBytes != 0);

        if (txDone && rxDone)
            break;

        if (waitedUs >= Ath10k::kBMICommunicationTimeoutUs) {
            bmiTimedOut = true;
            IOLog("Ath10kHal: BMI TIMEOUT waited=%u us tx=%u/%u rx=%u bytes=%u; state remains UNCERTAIN\n",
                  waitedUs, srcRead, txNext, dstRead, completedBytes);
            return false;
        }

        IOSleep(1);
        waitedUs += 1000;
    }

    if (completedBytes > responseLength) {
        IOLog("Ath10kHal: BMI ERROR response %u > buffer %u\n", completedBytes, responseLength);
        return false;
    }

    if (!bmiResponseBuffer.syncFromDevice()) {
        IOLog("Ath10kHal: BMI ERROR response syncFromDevice\n");
        return false;
    }
    bcopy(bmiResponseBuffer.virtualAddress(), response, completedBytes);

    // 清理描述符并重新发布，保证 ring 绕回时状态确定
    txDesc->nbytes = 0;
    rxDesc->nbytes = 0;
    OSSynchronizeIO();
    if (!ceSrcRings[kTxCE].syncForDevice() || !ceDstRings[kRxCE].syncForDevice()) {
        IOLog("Ath10kHal: BMI ERROR descriptor cleanup sync; DMA ownership uncertain\n");
        return false;
    }

    bmiTransferUncertain = false;
    IOLog("Ath10kHal: BMI exchange ok req=%u resp=%u waited=%u us\n",
          requestLength, completedBytes, waitedUs);
    return true;
}

bool Ath10kHal::
runBMIGetTargetInfo()
{
    bmiOk = false;
    bmiTargetLength = bmiTargetVersion = bmiTargetType = 0;

    const UInt32 request = Ath10k::kBMIGetTargetInfo;
    Ath10k::BMIGetTargetInfoResponse response{};

    IOLog("Ath10kHal: BMI_GET_TARGET_INFO begin\n");
    if (!bmiExchange(&request, sizeof(request), &response, sizeof(response))) {
        IOLog("Ath10kHal: BMI_GET_TARGET_INFO ERROR transport failed\n");
        return false;
    }

    bmiTargetLength  = response.length;
    bmiTargetVersion = response.version;
    bmiTargetType    = response.type;

    IOLog("Ath10kHal: BMI_GET_TARGET_INFO reply length=%u version=0x%08x type=%u\n",
          bmiTargetLength, bmiTargetVersion, bmiTargetType);

    if (bmiTargetLength != 12 || bmiTargetType != 8) {
        IOLog("Ath10kHal: BMI_GET_TARGET_INFO ERROR unexpected ABI length=%u type=%u\n",
              bmiTargetLength, bmiTargetType);
        return false;
    }
    // 版本号的权威期望值来自 payload Profile（QCA9377 hw1.1 = 0x05020001）。
    // payload 尚未集成到本 kext，这里只校验 ABI 不变量（length/type），
    // 版本比对留到 M0.1c-6 集成 payload 时执行。
    bmiOk = true;
    IOLog("Ath10kHal: BMI_GET_TARGET_INFO READY version=0x%08x (profile check deferred)\n",
          bmiTargetVersion);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-6：BMI 内存访问 / PLL / Boot Host Interest
//
// 移植自 Ath10kMac bmiSendOnly(5301) / bmiReadMemory(5246) /
// bmiWriteSOCRegister(5206) / bmiWritePLLWord(5212) /
// configureBootHostInterest(5952) / writeBootHIWord(5928)。
// ---------------------------------------------------------------------------
bool Ath10kHal::
bmiSendOnly(const void *request, UInt32 requestLength)
{
    static constexpr UInt32 kTxCE = Ath10k::kBMICENumToTarget;

    if (!request || requestLength < sizeof(UInt32) ||
        requestLength > Ath10k::kBMIMaxDataSize) {
        IOLog("Ath10kHal: BMI TX-only ERROR invalid request\n");
        return false;
    }
    if (ceDiagPoisoned) {
        IOLog("Ath10kHal: BMI TX-only BLOCKED (CE7 diagnostic ring poisoned)\n");
        return false;
    }
    if (!bmiOk || !bmiPrereqOk || !cePipesProgrammed || !cpuWoken) {
        IOLog("Ath10kHal: BMI TX-only ERROR not ready\n");
        return false;
    }
    if (bmiTransferUncertain || bmiTimedOut) {
        IOLog("Ath10kHal: BMI TX-only refused: uncertain state\n");
        return false;
    }

    // BMI_DONE 关闭 BMI 之后，只允许 DONE 本身通过（它就是在关闭后提交的）
    UInt32 opcode = 0;
    bcopy(request, &opcode, sizeof(opcode));
    const bool isDone = (opcode == Ath10k::kBMIDone);
    if (bmiClosed && !isDone) {
        IOLog("Ath10kHal: BMI TX-only refused: BMI already closed (opcode=%u)\n", opcode);
        return false;
    }
    if (!bmiRequestBuffer.allocated() || !ceSrcRings[kTxCE].allocated()) {
        IOLog("Ath10kHal: BMI TX-only ERROR buffers/rings missing\n");
        return false;
    }

    Ath10k::CESnapshot before{};
    const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    if (!Ath10k::readCESnapshot(regs, kTxCE, before) ||
        !validateBMIPipeStructure(kTxCE, before) ||
        before.srcWriteIndex >= entries || before.currentSrcRead >= entries ||
        before.srcWriteIndex != before.currentSrcRead) {
        IOLog("Ath10kHal: BMI TX-only ERROR CE0 structure/idle invalid\n");
        return false;
    }

    bzero(bmiRequestBuffer.virtualAddress(),
          static_cast<size_t>(bmiRequestBuffer.length()));
    bcopy(request, bmiRequestBuffer.virtualAddress(), requestLength);
    if (!bmiRequestBuffer.syncForDevice()) {
        IOLog("Ath10kHal: BMI TX-only ERROR request syncForDevice\n");
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    auto *desc = &ring[before.srcWriteIndex];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(bmiRequestBuffer.dmaAddress());
    desc->nbytes  = static_cast<UInt16>(requestLength);
    desc->flags   = Ath10k::kQCA6174CEDescriptorMetadataAnonymous;
    OSSynchronizeIO();

    if (!ceSrcRings[kTxCE].syncForDevice()) {
        IOLog("Ath10kHal: BMI TX-only ERROR ring syncForDevice\n");
        return false;
    }

    const UInt32 next = Ath10k::ceRingNext(before.srcWriteIndex, entries);
    const UInt32 base = Ath10k::ceBaseAddress(kTxCE);

    bmiTransferUncertain = true;
    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, next)) {
        IOLog("Ath10kHal: BMI TX-only ERROR submit failed; UNCERTAIN\n");
        return false;
    }
    OSSynchronizeIO();
    {
        UInt32 sb = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCESrcWriteIndex, sb) || sb != next) {
            IOLog("Ath10kHal: BMI TX-only ERROR index not latched; UNCERTAIN\n");
            return false;
        }
    }

    UInt32 waited = 0;
    for (;;) {
        OSSynchronizeIO();
        UInt32 srcRead = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead))
            return false;
        if (srcRead >= entries)
            return false;
        if (srcRead == next)
            break;
        if (waited >= Ath10k::kBMICommunicationTimeoutUs) {
            bmiTimedOut = true;
            IOLog("Ath10kHal: BMI TX-only TIMEOUT src=%u/%u; reset required\n", srcRead, next);
            return false;
        }
        IOSleep(1);
        waited += 1000;
    }

    desc->nbytes = 0;
    OSSynchronizeIO();
    if (!ceSrcRings[kTxCE].syncForDevice()) {
        IOLog("Ath10kHal: BMI TX-only descriptor cleanup sync failed; DMA ownership uncertain\n");
        return false;
    }

    bmiTransferUncertain = false;
    return true;
}

bool Ath10kHal::
bmiReadMemory(UInt32 targetAddress, void *outData, UInt32 length)
{
    if (!outData || !Ath10k::bmiMemoryRangeValid(targetAddress, length) || !bmiOk) {
        IOLog("Ath10kHal: BMI_READ_MEMORY ERROR invalid addr=0x%08x len=%u\n",
              targetAddress, length);
        return false;
    }

    auto *out = reinterpret_cast<UInt8 *>(outData);
    UInt32 remaining = length;
    UInt32 address = targetAddress;

    while (remaining != 0) {
        const UInt32 chunk = remaining > Ath10k::kBMIMaxDataSize
            ? Ath10k::kBMIMaxDataSize : remaining;

        Ath10k::BMIReadMemoryRequest request{};
        request.id = Ath10k::kBMIReadMemory;
        request.address = address;
        request.length = chunk;

        UInt8 response[Ath10k::kBMIMaxDataSize]{};
        UInt32 responseLength = chunk;

        if (!bmiExchange(&request, sizeof(request), response, responseLength)) {
            IOLog("Ath10kHal: BMI_READ_MEMORY ERROR transport addr=0x%08x bytes=%u\n",
                  address, chunk);
            return false;
        }
        if (responseLength != chunk) {
            IOLog("Ath10kHal: BMI_READ_MEMORY ERROR length addr=0x%08x got=%u want=%u\n",
                  address, responseLength, chunk);
            return false;
        }

        bcopy(response, out, chunk);
        address   += chunk;
        out       += chunk;
        remaining -= chunk;
    }
    return true;
}

bool Ath10kHal::
bmiWriteMemory(UInt32 targetAddress, const void *data, UInt32 length)
{
    if (!data || (targetAddress & 3u) ||
        !Ath10k::bmiMemoryRangeValid(targetAddress, length)) {
        IOLog("Ath10kHal: BMI_WRITE_MEMORY ERROR invalid addr=0x%08x len=%u\n",
              targetAddress, length);
        return false;
    }

    const auto *bytes = reinterpret_cast<const UInt8 *>(data);
    UInt32 remaining = length;
    UInt32 address = targetAddress;

    while (remaining != 0) {
        Ath10k::BMIWriteMemoryRequest request{};
        UInt32 consumed = 0;
        const UInt32 wireBytes = Ath10k::buildBMIWriteRequest(
            request, address, bytes, remaining, consumed);
        if (wireBytes == 0) {
            IOLog("Ath10kHal: BMI_WRITE_MEMORY ERROR build addr=0x%08x\n", address);
            return false;
        }
        if (!bmiSendOnly(&request, wireBytes)) {
            IOLog("Ath10kHal: BMI_WRITE_MEMORY ERROR transport addr=0x%08x\n", address);
            return false;
        }
        address   += consumed;
        bytes     += consumed;
        remaining -= consumed;
    }
    return true;
}

bool Ath10kHal::
bmiReadSOCRegister(UInt32 address, UInt32 &value)
{
    value = 0;
    if (!bmiOk || (address & 3u))
        return false;

    const Ath10k::BMIReadSOCRequest request{Ath10k::kBMIReadSOCRegister, address};
    UInt32 bytes = sizeof(value);
    return bmiExchange(&request, sizeof(request), &value, bytes) &&
           bytes == sizeof(value);
}

bool Ath10kHal::
bmiWriteSOCRegister(UInt32 address, UInt32 value)
{
    if (!bmiOk || !bmiPrereqOk || (address & 3u))
        return false;
    const Ath10k::BMIWriteSOCRequest request{Ath10k::kBMIWriteSOCRegister, address, value};
    return bmiSendOnly(&request, sizeof(request));
}

bool Ath10kHal::
bmiWritePLLWord(UInt32 address, UInt32 value)
{
    // PLL 只允许三步固定参数：0x404028=1、0x404020=1、0x404024=176MHz
    const bool parameter =
        (pll.step == 5  && address == 0x404028u && value == 1u) ||
        (pll.step == 12 && address == 0x404020u && value == 1u) ||
        (pll.step == 13 && address == 0x404024u &&
         hwCandidate && value == hwCandidate->targetCpuFrequencyHz);
    if (!parameter || !bmiOk || !bmiPrereqOk || !pll.attempted || pll.complete)
        return false;

    Ath10k::BMIWriteMemoryRequest request{};
    UInt32 consumed = 0;
    const UInt32 bytes = Ath10k::buildBMIWriteRequest(
        request, address, reinterpret_cast<const UInt8 *>(&value), sizeof(value), consumed);
    if (bytes != 16 || consumed != sizeof(value) || !bmiSendOnly(&request, bytes))
        return false;

    IOLog("Ath10kHal: PLL BMI_WRITE_MEMORY ok addr=0x%08x value=0x%08x step=%u\n",
          address, value, pll.step);
    return true;
}

bool Ath10kHal::
configureTargetPLL()
{
    pllOk = false;
    if (!hwCandidate || !bmiOk || !bmiPrereqOk)
        return false;

    const bool ok = Ath10k::configurePLL(
        pll, hwCandidate->targetCpuFrequencyHz,
        [this](UInt32 a, UInt32 &v) { return bmiReadSOCRegister(a, v); },
        [this](UInt32 a, UInt32 v) { return bmiWriteSOCRegister(a, v); },
        [this](UInt32 a, UInt32 v) { return bmiWritePLLWord(a, v); },
        [](UInt32 us) { IODelay(us); },
        []() -> UInt64 {
            uint64_t t = 0, n = 0;
            clock_get_uptime(&t);
            absolutetime_to_nanoseconds(t, &n);
            return n / 1000;
        });

    pllOk = ok;
    IOLog("Ath10kHal: PLL %s ref=%u ref-hz=%u step=%u polls=%u\n",
          pll.status, pll.reference, pll.referenceHz, pll.step, pll.polls);
    return ok;
}

bool Ath10kHal::
runBMIBoardPrerequisiteProbe()
{
    bmiPrereqOk = false;
    hiBoardData = hiBoardDataInit = hiEarlyAlloc = 0xffffffffu;
    hiInterconnect = hiOptionFlag2 = hiCalData = 0xffffffffu;

    const struct { const char *name; UInt32 address; UInt32 *slot; } words[] = {
        {"hi_board_data",             Ath10k::kHostInterestBoardDataAddress,     &hiBoardData},
        {"hi_board_data_initialized", Ath10k::kHostInterestBoardDataInitAddress, &hiBoardDataInit},
        {"hi_early_alloc",            Ath10k::kHostInterestEarlyAllocAddress,    &hiEarlyAlloc},
        {"hi_interconnect_state",     Ath10k::kHostInterestInterconnectAddress,  &hiInterconnect},
        {"hi_option_flag2",           Ath10k::kHostInterestOptionFlag2Address,   &hiOptionFlag2},
        {"hi_cal_data",               Ath10k::kHostInterestCalDataAddress,       &hiCalData},
    };

    for (const auto &w : words) {
        if (!bmiReadMemory(w.address, w.slot, sizeof(UInt32))) {
            IOLog("Ath10kHal: BMI prereq ERROR read %s (0x%08x)\n", w.name, w.address);
            return false;
        }
        IOLog("Ath10kHal: BMI prereq %-28s = 0x%08x\n", w.name, *w.slot);
    }

    // board data 指针必须落在保留的 board RAM 区间内
    if (hiBoardData == 0 || hiBoardData == 0xffffffffu ||
        hiBoardData < 0x401000u || hiBoardData >= 0x404000u) {
        IOLog("Ath10kHal: BMI prereq ERROR board pointer 0x%08x outside board RAM\n",
              hiBoardData);
        return false;
    }

    bmiPrereqOk = true;
    IOLog("Ath10kHal: BMI prereq READY board=0x%08x init=%u interconnect=0x%08x\n",
          hiBoardData, hiBoardDataInit, hiInterconnect);
    return true;
}

bool Ath10kHal::
verifyBootHIWord(UInt32 address, UInt32 value)
{
    if (!Ath10k::isBootHIWord(address))
        return false;

    UInt32 observed = 0xffffffffu;
    if (!bmiReadMemory(address, &observed, sizeof(UInt32)) || observed != value) {
        IOLog("Ath10kHal: BOOT HI VERIFY FAILED addr=0x%08x expected=0x%08x observed=0x%08x\n",
              address, value, observed);
        return false;
    }
    return true;
}

bool Ath10kHal::
writeBootHIWord(UInt32 address, UInt32 value)
{
    if (!bmiPrereqOk || !Ath10k::isBootHIWord(address))
        return false;

    Ath10k::BMIWriteMemoryRequest request{};
    UInt32 consumed = 0;
    const UInt32 wireBytes = Ath10k::buildBMIWriteRequest(
        request, address, reinterpret_cast<const UInt8 *>(&value), sizeof(value), consumed);
    if (wireBytes != 16 || consumed != 4 || !bmiSendOnly(&request, wireBytes))
        return false;

    ++hiWordsWritten;
    if (!verifyBootHIWord(address, value))
        return false;

    IOLog("Ath10kHal: BOOT HI VERIFIED addr=0x%08x value=0x%08x\n", address, value);
    return true;
}

bool Ath10kHal::
configureBootHostInterest()
{
    bootHIOk = false;
    bootHIOptionBefore = bootHIOptionApplied = 0xffffffffu;
    hiWordsWritten = 0;

    if (!bmiOk || !bmiPrereqOk)
        return false;

    // 与 ath10k_init_configure_target() 同序
    if (!writeBootHIWord(Ath10k::kBootHIApp, Ath10k::kBootHTCProtocolVersion))
        return false;
    if (!bmiReadMemory(Ath10k::kBootHIOption, &bootHIOptionBefore, sizeof(UInt32)) ||
        bootHIOptionBefore == 0xffffffffu)
        return false;

    bootHIOptionApplied = bootHIOptionBefore | Ath10k::kBootHIOptionBits;

    if (!writeBootHIWord(Ath10k::kBootHIOption, bootHIOptionApplied) ||
        !writeBootHIWord(Ath10k::kBootHIHostBE, 0) ||
        !writeBootHIWord(Ath10k::kBootHIFWSwap, 0) ||
        !writeBootHIWord(Ath10k::kBootHIPCIId, pciDeviceId))
        return false;

    bootHIOk = true;
    IOLog("Ath10kHal: BOOT HI CONFIGURED protocol=%u option=0x%08x->0x%08x pci-id=0x%04x\n",
          Ath10k::kBootHTCProtocolVersion, bootHIOptionBefore,
          bootHIOptionApplied, pciDeviceId);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-7：board data 上传
//
// 移植自 Ath10kMac runBMIBoardUploadTest(5426)。这是规格里标注的
// 「非破坏性里程碑」：board 8124 B 写入 target ROM 提供的地址后逐字节回读，
// 全部一致则证明 BMI 大块传输可靠，且不动固件执行区。
// ---------------------------------------------------------------------------
bool Ath10kHal::
runBMIBoardUpload()
{
    boardWriteOk = boardVerifyOk = false;
    boardBytes = 0;

    if (!payloadSelected || !payloadProfile || !payloadProfile->available) {
        IOLog("Ath10kHal: board upload ERROR no payload for this card\n");
        return false;
    }
    if (!bmiOk || !bmiPrereqOk || !bootHIOk) {
        IOLog("Ath10kHal: board upload ERROR BMI/Boot HI not ready\n");
        return false;
    }
    if (!payloadProfile->boardAddressValid(hiBoardData)) {
        IOLog("Ath10kHal: board upload ERROR board addr 0x%08x invalid for %u bytes\n",
              hiBoardData, payloadProfile->kBoardSize);
        return false;
    }

    boardBytes = payloadProfile->kBoardSize;
    IOLog("Ath10kHal: board upload begin addr=0x%08x bytes=%u key=%s\n",
          hiBoardData, boardBytes, payloadProfile->kBoardKey);

    // 1) 写入 board data
    if (!bmiWriteMemory(hiBoardData, payloadProfile->kBoard, boardBytes)) {
        IOLog("Ath10kHal: board upload ERROR write failed\n");
        return false;
    }
    boardWriteOk = true;

    // 2) 分块回读并逐字节比对（避免在内核栈上放 8 KB）
    UInt8 verify[Ath10k::kBMIMaxDataSize];
    UInt32 offset = 0;
    while (offset < boardBytes) {
        UInt32 chunk = boardBytes - offset;
        if (chunk > Ath10k::kBMIMaxDataSize)
            chunk = Ath10k::kBMIMaxDataSize;

        if (!bmiReadMemory(hiBoardData + offset, verify, chunk)) {
            IOLog("Ath10kHal: board upload ERROR readback at 0x%08x\n", hiBoardData + offset);
            return false;
        }
        if (bcmp(verify, payloadProfile->kBoard + offset, chunk) != 0) {
            IOLog("Ath10kHal: board upload ERROR mismatch at 0x%08x (%u bytes)\n",
                  hiBoardData + offset, chunk);
            return false;
        }
        offset += chunk;
    }
    boardVerifyOk = true;

    // 3) 主动置位 hi_board_data_initialized 并回读验证
    //    注意：这个标志由 host 写入，不是等 ROM 自己置位
    //    （Ath10kMac runBMIBoardUploadTest 的做法，真机验证过）
    const UInt32 initialized = 1;
    UInt32 observed = 0xffffffffu;
    if (!bmiWriteMemory(Ath10k::kHostInterestBoardDataInitAddress,
                        &initialized, sizeof(initialized))) {
        IOLog("Ath10kHal: board upload ERROR cannot write init flag\n");
        return false;
    }
    if (!bmiReadMemory(Ath10k::kHostInterestBoardDataInitAddress,
                       &observed, sizeof(observed)) ||
        observed != 1) {
        IOLog("Ath10kHal: board upload ERROR init flag readback=%u expected=1\n", observed);
        return false;
    }
    hiBoardDataInit = observed;

    IOLog("Ath10kHal: board upload VERIFIED bytes=%u init=1 (written by host); OTP stage may follow\n",
          boardBytes);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-8：OTP 下载与执行
//
// 移植自 Ath10kMac bmiLZStreamStart(5589) / bmiLZData(5615) / runBMIOtpTest(5642)。
// 流程：LZ_STREAM_START(0x1234) → LZ_DATA × N → LZ_STREAM_START(0) → BMI_EXECUTE
// 对齐 Linux ath10k_bmi_fast_download：4 字节对齐的头部 + 独立的零填充尾部。
// ---------------------------------------------------------------------------
bool Ath10kHal::
bmiLZStreamStart(UInt32 address)
{
    if (!otpAttempted || !boardUploadOk || otpStreamClosed || otpExecuteAttempted)
        return false;

    if (address == Ath10k::kQCA6174OTPLoadAddress) {
        if (otpStreamStarted)
            return false;             // 只能开始一次
    } else if (address == 0) {
        // 收尾时必须已发送全部对齐后的字节
        if (!otpStreamStarted || !payloadSelected ||
            otpWireBytesSent != ((payloadProfile->kOTPSize + 3u) & ~3u))
            return false;
    } else {
        return false;
    }

    const Ath10k::BMILZStreamStartRequest request{Ath10k::kBMILZStreamStart, address};
    if (!bmiSendOnly(&request, sizeof(request)))
        return false;

    if (address == 0)
        otpStreamClosed = true;
    else
        otpStreamStarted = true;

    IOLog("Ath10kHal: OTP LZ_STREAM_START ok address=0x%08x\n", address);
    return true;
}

bool Ath10kHal::
bmiLZData(const UInt8 *data, UInt32 length)
{
    if (!payloadSelected)
        return false;

    const UInt32 paddedSize = (payloadProfile->kOTPSize + 3u) & ~3u;
    if (!data || length == 0 || (length & 3u) || !otpStreamStarted ||
        otpStreamClosed || otpExecuteAttempted || otpWireBytesSent > paddedSize ||
        length > paddedSize - otpWireBytesSent)
        return false;

    UInt32 offset = 0;
    while (offset < length) {
        Ath10k::BMILZDataRequest request{};
        UInt32 consumed = 0;
        const UInt32 wireSize = Ath10k::buildBMILZDataRequest(
            request, data + offset, length - offset, consumed);
        if (!wireSize || !bmiSendOnly(&request, wireSize)) {
            IOLog("Ath10kHal: OTP LZ_DATA FAILED sent=%u command=%u\n",
                  otpWireBytesSent, otpLZDataCommands + 1);
            return false;
        }
        offset           += consumed;
        otpWireBytesSent += consumed;
        ++otpLZDataCommands;
    }
    return true;
}

bool Ath10kHal::
runBMIOtp()
{
    otpDownloadOk = otpExecuteOk = otpResultAccepted = false;
    otpResult = 0xffffffffu;
    otpWireBytesSent = 0;
    otpLZDataCommands = 0;
    otpStreamStarted = otpStreamClosed = otpExecuteAttempted = false;
    otpStatus = "prerequisite-mismatch";

    if (otpAttempted)
        return false;                 // 同一次上电内不允许重来
    if (!boardUploadOk || !bmiOk || !bmiPrereqOk || !payloadSelected ||
        payloadProfile->kOTPSize == 0) {
        IOLog("Ath10kHal: OTP BLOCKED: verified board/payload required\n");
        return false;
    }

    otpAttempted = true;
    otpStatus = "lz-start-failed";
    IOLog("Ath10kHal: OTP BEGIN bytes=%u sha=%s load=0x%08x ignore-result=%s\n",
          payloadProfile->kOTPSize, payloadProfile->kOTPSHA256,
          Ath10k::kQCA6174OTPLoadAddress,
          payloadProfile->kOTPIgnoreResult ? "yes" : "no");

    if (!bmiLZStreamStart(Ath10k::kQCA6174OTPLoadAddress))
        return false;

    const UInt32 head = payloadProfile->kOTPSize & ~3u;
    const UInt32 tail = payloadProfile->kOTPSize - head;

    otpStatus = "lz-data-failed";
    if (head && !bmiLZData(payloadProfile->kOTP, head))
        return false;
    if (tail) {
        UInt8 trailer[4]{};
        bcopy(payloadProfile->kOTP + head, trailer, tail);
        if (!bmiLZData(trailer, sizeof(trailer)))
            return false;
    }
    otpStatus = "lz-flush-failed";
    if (!bmiLZStreamStart(0))
        return false;

    otpDownloadOk = true;
    IOLog("Ath10kHal: OTP LZ download ok wire-bytes=%u commands=%u\n",
          otpWireBytesSent, otpLZDataCommands);

    // BMI_EXECUTE 执行 OTP
    const Ath10k::BMIExecuteRequest request{Ath10k::kBMIExecute,
                                            Ath10k::kQCA6174OTPLoadAddress,
                                            Ath10k::kQCA6174OTPExecuteParam};
    UInt32 result = 0xffffffffu;
    UInt32 responseBytes = sizeof(result);
    otpExecuteAttempted = true;
    otpStatus = "execute-transport-failed";

    if (!bmiExchange(&request, sizeof(request), &result, responseBytes))
        return false;
    if (responseBytes != sizeof(result)) {
        otpStatus = "execute-response-size-invalid";
        IOLog("Ath10kHal: OTP EXECUTE invalid response bytes=%u\n", responseBytes);
        return false;
    }

    otpExecuteOk = true;
    otpResult = result;
    otpResultAccepted = Ath10k::otpResultAccepted(result, payloadProfile->kOTPIgnoreResult);
    otpStatus = !otpResultAccepted ? "otp-result-rejected"
               : (result != 0 ? "returned-nonzero-accepted" : "returned-zero");

    IOLog("Ath10kHal: OTP EXECUTE result=0x%08x accepted=%s status=%s\n",
          result, otpResultAccepted ? "yes" : "no", otpStatus);
    return otpResultAccepted;
}

// ---------------------------------------------------------------------------
// M0.1c-9：WLAN 固件下载
//
// 与 OTP 同一套 BMI LZ 机制，但量大 30 倍（727 KB / 2932 条命令）。
// 移植自 Ath10kMac bmiFirmwareLZStart(5712) / bmiFirmwareLZData(5732) /
// verifyFirmwareSegments(5764) / runBMIFirmwareDownloadTest(5811)。
// 注意：本阶段**不发 BMI_DONE**，DONE 属 M0.1c-10。
// ---------------------------------------------------------------------------
bool Ath10kHal::
bmiFirmwareLZStart(UInt32 address)
{
    // 前置：固件阶段已开始、OTP 已完成且结果被接受、流尚未关闭
    if (!fwAttempted || !otpDownloadOk || !otpExecuteOk || !otpResultAccepted ||
        fwStreamClosed) {
        IOLog("Ath10kHal: WLAN LZ start blocked attempted=%d otp-dl=%d otp-exec=%d otp-accepted=%d closed=%d\n",
              (int)fwAttempted, (int)otpDownloadOk, (int)otpExecuteOk,
              (int)otpResultAccepted, (int)fwStreamClosed);
        return false;
    }

    if (address == Ath10k::kQCA6174FirmwareLoadAddress) {
        if (fwStreamStarted)
            return false;
    } else if (address == 0) {
        if (!fwStreamStarted || !payloadSelected ||
            fwWireBytesSent != ((payloadProfile->kFirmwareSize + 3u) & ~3u))
            return false;
    } else {
        return false;
    }

    const Ath10k::BMILZStreamStartRequest request{Ath10k::kBMILZStreamStart, address};
    if (!bmiSendOnly(&request, sizeof(request)))
        return false;

    if (address == 0)
        fwStreamClosed = true;
    else
        fwStreamStarted = true;

    IOLog("Ath10kHal: WLAN LZ_STREAM_START ok address=0x%08x\n", address);
    return true;
}

bool Ath10kHal::
bmiFirmwareLZData(const UInt8 *data, UInt32 length)
{
    if (!payloadSelected)
        return false;

    const UInt32 paddedSize = (payloadProfile->kFirmwareSize + 3u) & ~3u;
    if (!data || length == 0 || (length & 3u) || !fwStreamStarted ||
        fwStreamClosed || fwWireBytesSent > paddedSize ||
        length > paddedSize - fwWireBytesSent)
        return false;

    UInt32 offset = 0;
    while (offset < length) {
        Ath10k::BMILZDataRequest request{};
        UInt32 consumed = 0;
        const UInt32 wireSize = Ath10k::buildBMILZDataRequest(
            request, data + offset, length - offset, consumed);
        if (!wireSize || !bmiSendOnly(&request, wireSize)) {
            IOLog("Ath10kHal: WLAN LZ_DATA FAILED sent=%u command=%u\n",
                  fwWireBytesSent, fwLZDataCommands + 1);
            return false;
        }
        offset           += consumed;
        fwWireBytesSent  += consumed;
        ++fwLZDataCommands;

        if ((fwLZDataCommands % 512u) == 0)
            IOLog("Ath10kHal: WLAN LZ progress %u/%u bytes, %u commands\n",
                  fwWireBytesSent, paddedSize, fwLZDataCommands);
    }
    return true;
}

bool Ath10kHal::
verifyFirmwareSegments()
{
    fwReadbackBytes = 0;
    fwVerifiedSegments = 0;
    fwFailedSegment = 0xffffffffu;
    fwReadbackOk = false;

    if (!payloadSelected)
        return false;

    for (UInt32 index = 0; index < payloadProfile->kFirmwareSegmentCount; ++index) {
        const auto &segment = payloadProfile->kFirmwareSegments[index];
        fwFailedSegment = index;

        if (!segment.length || (segment.address & 3u) ||
            segment.offset > payloadProfile->kFirmwareSize ||
            segment.length > payloadProfile->kFirmwareSize - segment.offset) {
            IOLog("Ath10kHal: WLAN readback ERROR segment %u invalid\n", index);
            return false;
        }

        for (UInt32 offset = 0; offset < segment.length; ) {
            UInt8 buffer[Ath10k::kBMIMaxDataSize]{};
            UInt32 count = segment.length - offset;
            if (count > sizeof(buffer))
                count = sizeof(buffer);

            // 按整字读，只比较实际段内字节：末段长度为奇数，RAM 填充值未定义
            const UInt32 readSize = (count + 3u) & ~3u;
            if (!bmiReadMemory(segment.address + offset, buffer, readSize)) {
                IOLog("Ath10kHal: WLAN readback ERROR segment=%u addr=0x%08x\n",
                      index, segment.address + offset);
                return false;
            }

            const UInt8 *expected = payloadProfile->kFirmware + segment.offset + offset;
            if (bcmp(buffer, expected, count) != 0) {
                UInt32 differing = 0;
                while (differing < count && buffer[differing] == expected[differing])
                    ++differing;
                IOLog("Ath10kHal: WLAN readback MISMATCH segment=%u addr=0x%08x expected=%02x actual=%02x\n",
                      index, segment.address + offset + differing,
                      expected[differing], buffer[differing]);
                return false;
            }
            offset           += count;
            fwReadbackBytes  += count;
        }
        ++fwVerifiedSegments;
        IOLog("Ath10kHal: WLAN readback VERIFIED segment=%u bytes=%u total=%u\n",
              index, segment.length, fwReadbackBytes);
    }

    fwFailedSegment = 0xffffffffu;
    fwReadbackOk = (fwVerifiedSegments == payloadProfile->kFirmwareSegmentCount) &&
                   (fwReadbackBytes == payloadProfile->kFirmwareSegmentDataBytes);
    return fwReadbackOk;
}

bool Ath10kHal::
runBMIFirmwareDownload()
{
    fwDownloadOk = fwReadbackOk = false;
    fwWireBytesSent = 0;
    fwLZDataCommands = 0;
    fwReadbackBytes = 0;
    fwVerifiedSegments = 0;
    fwFailedSegment = 0xffffffffu;
    fwPostVersion = fwPostType = 0xffffffffu;
    fwStreamStarted = fwStreamClosed = false;
    fwStatus = "prerequisite-mismatch";

    if (fwAttempted)
        return false;                 // 不允许重试已部分下载的镜像
    if (!boardUploadOk || !otpDownloadOk || !otpExecuteOk || !otpResultAccepted ||
        !bmiOk || !payloadSelected) {
        IOLog("Ath10kHal: WLAN download BLOCKED: board/OTP prerequisites\n");
        return false;
    }

    fwAttempted = true;
    fwStatus = "lz-start-failed";
    IOLog("Ath10kHal: WLAN BEGIN version=%s bytes=%u sha=%s otp-result=0x%08x\n",
          payloadProfile->kFirmwareVersion, payloadProfile->kFirmwareSize,
          payloadProfile->kFirmwareSHA256, otpResult);

    if (!bmiFirmwareLZStart(Ath10k::kQCA6174FirmwareLoadAddress))
        return false;

    const UInt32 head = payloadProfile->kFirmwareSize & ~3u;
    const UInt32 tail = payloadProfile->kFirmwareSize - head;

    fwStatus = "lz-data-failed";
    if (head && !bmiFirmwareLZData(payloadProfile->kFirmware, head))
        return false;
    if (tail) {
        UInt8 trailer[4]{};
        bcopy(payloadProfile->kFirmware + head, trailer, tail);
        if (!bmiFirmwareLZData(trailer, sizeof(trailer)))
            return false;
    }

    fwStatus = "lz-flush-failed";
    if (!bmiFirmwareLZStart(0))
        return false;

    fwDownloadOk = true;
    IOLog("Ath10kHal: WLAN LZ download ok wire-bytes=%u commands=%u\n",
          fwWireBytesSent, fwLZDataCommands);

    // 下载后复读 GET_TARGET_INFO，确认 ABI 未变
    fwStatus = "post-download-bmi-failed";
    const UInt32 command = Ath10k::kBMIGetTargetInfo;
    Ath10k::BMIGetTargetInfoResponse response{};
    UInt32 responseLength = sizeof(response);
    if (!bmiExchange(&command, sizeof(command), &response, responseLength))
        return false;

    fwPostVersion = response.version;
    fwPostType    = response.type;

    if (responseLength != sizeof(response) ||
        response.length != sizeof(response) ||
        response.version != bmiTargetVersion ||
        response.type != bmiTargetType) {
        IOLog("Ath10kHal: WLAN post-download GET_TARGET_INFO mismatch len=%u ver=0x%08x type=%u\n",
              responseLength, response.version, response.type);
        return false;
    }
    IOLog("Ath10kHal: WLAN post-download GET_TARGET_INFO stable ver=0x%08x\n", response.version);

    // 6 段回读校验
    fwStatus = "readback-failed";
    if (!verifyFirmwareSegments())
        return false;

    fwStatus = "download-verified";
    IOLog("Ath10kHal: WLAN DOWNLOAD VERIFIED image=%u data=%u segments=%u entry=0x%08x; BMI_DONE not sent yet\n",
          payloadProfile->kFirmwareSize, fwReadbackBytes, fwVerifiedSegments,
          payloadProfile->kFirmwareEntryAddress);
    return true;
}

// ---------------------------------------------------------------------------
// M0.1c-10：Boot HI 收尾 / BMI_DONE / HTC READY
//
// 移植自 Ath10kMac finishBootHostInterest(5999) / prepareHTCReadyReceive(6026) /
// waitForHTCReady(6081)。这一步是单向的：
//   - BMI_DONE 一旦提交，CE1 永久归固件所有，不能再发任何 BMI 命令
//   - bmiClosed 在 doorbell 之前置位，即使 MMIO 失败也不允许重试
// ---------------------------------------------------------------------------
bool Ath10kHal::
verifyBootHIOptionsAfterDownload()
{
    bootHIOptionAfterDownload = 0xffffffffu;
    if (!bmiReadMemory(Ath10k::kBootHIOption, &bootHIOptionAfterDownload, sizeof(UInt32))) {
        IOLog("Ath10kHal: BOOT HI OPTION read failed\n");
        return false;
    }

    // 允许固件追加 HI_OPTION_BMI_CRED_LIMIT(bit1)，其余位必须保持
    if (!Ath10k::bootHIOptionMatchesAfterDownload(bootHIOptionApplied,
                                                  bootHIOptionAfterDownload)) {
        IOLog("Ath10kHal: BOOT HI OPTION verify FAILED applied=0x%08x observed=0x%08x\n",
              bootHIOptionApplied, bootHIOptionAfterDownload);
        return false;
    }

    const UInt32 changed = bootHIOptionApplied ^ bootHIOptionAfterDownload;
    IOLog("Ath10kHal: BOOT HI OPTION verified applied=0x%08x observed=0x%08x changed=0x%08x credit-limit-added=%s\n",
          bootHIOptionApplied, bootHIOptionAfterDownload, changed,
          changed == Ath10k::kBootHIOptionBMICreditLimit ? "yes" : "no");
    return true;
}

bool Ath10kHal::
finishBootHostInterest()
{
    uartDisabled = false;
    preDoneHIVerified = false;

    if (!bootHIOk || !fwReadbackOk || bmiClosed || htcRxOwned) {
        IOLog("Ath10kHal: BOOT HI finish BLOCKED boot-hi=%d fw-readback=%d bmi-closed=%d rx-owned=%d\n",
              (int)bootHIOk, (int)fwReadbackOk, (int)bmiClosed, (int)htcRxOwned);
        return false;
    }

    // ath10k_init_uart()：固件下载后关闭 UART 输出
    if (!writeBootHIWord(Ath10k::kBootHISerial, 0))
        return false;
    uartDisabled = true;

    if (!verifyBootHIWord(Ath10k::kBootHIApp, Ath10k::kBootHTCProtocolVersion) ||
        !verifyBootHIOptionsAfterDownload() ||
        !verifyBootHIWord(Ath10k::kBootHIHostBE, 0) ||
        !verifyBootHIWord(Ath10k::kBootHIFWSwap, 0) ||
        !verifyBootHIWord(Ath10k::kBootHIPCIId, pciDeviceId)) {
        IOLog("Ath10kHal: BOOT HI final verify FAILED\n");
        return false;
    }

    UInt32 board = 0, initialized = 0;
    if (!bmiReadMemory(Ath10k::kHostInterestBoardDataAddress, &board, sizeof(board)) ||
        !bmiReadMemory(Ath10k::kHostInterestBoardDataInitAddress, &initialized, sizeof(initialized)) ||
        board != hiBoardData || initialized != 1) {
        IOLog("Ath10kHal: BOOT HI final check board=0x%08x init=%u FAILED\n", board, initialized);
        return false;
    }

    preDoneHIVerified = true;
    IOLog("Ath10kHal: BOOT HI FINAL VERIFIED writes=%u UART=off board=0x%08x init=%u\n",
          hiWordsWritten, board, initialized);
    return true;
}

bool Ath10kHal::
prepareHTCReadyReceive()
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;   // CE1

    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    // Ownership is monotonic once CE1's producer index may have been published.
    // Check the one-shot state before resetting any flags; otherwise a second
    // call could hide device ownership and overwrite a live DMA buffer.
    if (htcRxOwned || htcRxPosted || htcRxCompleted || bmiClosed || doneAttempted) {
        IOLog("Ath10kHal: HTC RX arm BLOCKED (one-shot state owned=%d posted=%d completed=%d bmi-closed=%d done-attempted=%d)\n",
              (int)htcRxOwned, (int)htcRxPosted, (int)htcRxCompleted,
              (int)bmiClosed, (int)doneAttempted);
        return false;
    }

    htcRxPosted = false;
    htcRxCompleted = false;
    htcRxBytes = 0;
    htcPrefixBytes = 0;
    htcFwIndicator = 0xffffffffu;
    htcStatus = "not-run";

    if (!preDoneHIVerified || !uartDisabled || bmiTransferUncertain ||
        !cePipesProgrammed) {
        IOLog("Ath10kHal: HTC RX arm BLOCKED pre-done=%d uart=%d bmi-uncertain=%d ce=%d\n",
              (int)preDoneHIVerified, (int)uartDisabled,
              (int)bmiTransferUncertain, (int)cePipesProgrammed);
        return false;
    }

    Ath10k::CESnapshot before{};
    if (!Ath10k::readCESnapshot(regs, kRxCE, before) ||
        !validateBMIPipeStructure(kRxCE, before) ||
        (before.ctrl1 & Ath10k::kCECtrl1DmaxMask) != Ath10k::kHTCReadyBufferBytes ||
        before.dstWriteIndex >= entries || before.currentDstRead >= entries ||
        before.dstWriteIndex != before.currentDstRead) {
        IOLog("Ath10kHal: HTC RX arm ERROR CE1 structure/idle invalid dmax=0x%x w/r=%u/%u\n",
              before.ctrl1 & Ath10k::kCECtrl1DmaxMask, before.dstWriteIndex,
              before.currentDstRead);
        return false;
    }

    // 固件崩溃指示：bit0
    if (!regs.read32(Ath10k::kQca6174RegisterLayout.fwIndicatorAddress, htcFwIndicator) ||
        htcFwIndicator == 0xffffffffu) {
        IOLog("Ath10kHal: HTC RX arm ERROR cannot read FW_INDICATOR\n");
        return false;
    }
    if (htcFwIndicator & Ath10k::kFwIndicatorEventPending) {
        htcStatus = "firmware-crash-indicated";
        IOLog("Ath10kHal: HTC RX arm ERROR firmware crash indicated 0x%08x\n", htcFwIndicator);
        return false;
    }

    if (!htcReadyBuffer.allocated() &&
        !htcReadyBuffer.allocate(Ath10k::kHTCReadyBufferBytes,
                                 Ath10k::kCEDescriptorRingAlign, nullptr)) {
        IOLog("Ath10kHal: HTC RX arm ERROR buffer alloc reason=%s\n",
              htcReadyBuffer.allocationFailure());
        return false;
    }
    if (htcReadyBuffer.length() != Ath10k::kHTCReadyBufferBytes)
        return false;

    bzero(htcReadyBuffer.virtualAddress(), static_cast<size_t>(htcReadyBuffer.length()));
    if (!htcReadyBuffer.syncForDevice())
        return false;

    htcRxSlot = before.dstWriteIndex;
    htcRxNext = Ath10k::ceRingNext(htcRxSlot, entries);
    htcRxRead = before.currentDstRead;

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *desc = &ring[htcRxSlot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(htcReadyBuffer.dmaAddress());
    OSSynchronizeIO();

    if (!ceDstRings[kRxCE].syncForDevice())
        return false;

    // CE1 从此归固件所有；CE0 还剩唯一一条命令 BMI_DONE
    htcRxOwned = true;

    const UInt32 doorbell = Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCEDstWriteIndex;
    if (!regs.write32(doorbell, htcRxNext) ||
        !regs.read32(doorbell, htcRxWrite) || htcRxWrite != htcRxNext) {
        IOLog("Ath10kHal: HTC RX arm ERROR doorbell readback=%u expected=%u\n",
              htcRxWrite, htcRxNext);
        return false;
    }

    htcRxPosted = true;
    htcStatus = "rx-armed";
    IOLog("Ath10kHal: HTC RX ARMED CE1 slot=%u next=%u bytes=%u dma=0x%08x fw-indicator=0x%08x\n",
          htcRxSlot, htcRxNext, Ath10k::kHTCReadyBufferBytes,
          static_cast<UInt32>(htcReadyBuffer.dmaAddress()), htcFwIndicator);
    return true;
}

bool Ath10kHal::
bmiSendDone()
{
    if (bmiClosed || doneAttempted)
        return false;
    if (!htcRxPosted || !htcRxOwned || !preDoneHIVerified) {
        IOLog("Ath10kHal: BMI_DONE BLOCKED rx-posted=%d rx-owned=%d pre-done=%d\n",
              (int)htcRxPosted, (int)htcRxOwned, (int)preDoneHIVerified);
        return false;
    }

    // 在 doorbell 之前永久关闭 BMI：即使后面 MMIO 失败也不允许再发任何命令
    bmiClosed = true;
    doneAttempted = true;

    const UInt32 command = Ath10k::kBMIDone;
    IOLog("Ath10kHal: BMI_DONE submit (one-way; BMI closed)\n");
    if (!bmiSendOnly(&command, sizeof(command))) {
        IOLog("Ath10kHal: BMI_DONE transport FAILED; bring-up cannot continue\n");
        return false;
    }

    doneSent = true;
    IOLog("Ath10kHal: BMI_DONE consumed by CE0; waiting for HTC READY\n");
    return true;
}

bool Ath10kHal::
waitForHTCReady()
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;   // CE1

    htcReadyOk = false;
    htcWaitMs = 0;
    htcParseError = "none";
    runtimeRxSlot = runtimeRxNext = 0xffffffffu;
    htcCtrlTxCount = htcCtrlRxCount = 0;
    htcControlTxPoisoned = false; // BMI 已结束；建立新的 HTC 控制 TX 阶段
    htcCtrlLastWaitMs = 0;
    htcServicesOk = false;
    htcServiceStatus = "not-run";
    wmiEndpoint = httEndpoint = 0xff;
    wmiMaxMessageSize = httMaxMessageSize = 0;
    wmiRxSlot = wmiRxNext = 0xffffffffu;
    wmiRxBytes = wmiEventId = wmiWaitMs = 0;
    setupCompleteSent = wmiServiceReady = false;
    wmiServiceBits = 0;
    for (UInt32 i = 0; i < 4; ++i) wmiServiceBitmap[i] = 0;
    for (UInt32 i = 0; i < 6; ++i) wmiAbi[i] = 0;
    wmiAbiPresent = false;
    wmiEvtPrefixBytes = 0;
    bzero(wmiEvtPrefix, sizeof(wmiEvtPrefix));
    wmiStatus = "not-run";
    wmiParseError = "none";
    htcStatus = "not-run";

    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (!doneSent || !bmiClosed || !htcRxPosted || !htcRxOwned ||
        htcRxCompleted || htcRxSlot >= entries || !htcReadyBuffer.allocated())
        return false;

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    const auto *desc = &ring[htcRxSlot];

    for (;;) {
        htcStatus = "htc-mmio-failed";
        OSSynchronizeIO();

        if (!regs.read32(Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCECurrentDstRead, htcRxRead) ||
            htcRxRead >= entries ||
            (htcRxRead != htcRxSlot && htcRxRead != htcRxNext) ||
            !regs.read32(Ath10k::kQca6174RegisterLayout.fwIndicatorAddress, htcFwIndicator) ||
            htcFwIndicator == 0xffffffffu)
            return false;

        if (htcFwIndicator & Ath10k::kFwIndicatorEventPending) {
            htcStatus = "firmware-crash-indicated";
            IOLog("Ath10kHal: HTC READY firmware crash indicated 0x%08x\n", htcFwIndicator);
            return false;
        }

        htcStatus = "htc-ring-sync-failed";
        if (!ceDstRings[kRxCE].syncFromDevice())
            return false;

        htcRxBytes = desc->nbytes;
        if (htcRxBytes != 0)
            break;   // 描述符完成即为权威，即使 DRRI 还没走

        if (htcWaitMs >= Ath10k::kHTCReadyTimeoutMs) {
            htcStatus = "htc-ready-timeout";
            IOLog("Ath10kHal: HTC READY TIMEOUT waited=%u ms CE1 w/r=%u/%u slot=%u bytes=%u fw=0x%08x\n",
                  htcWaitMs, htcRxWrite, htcRxRead, htcRxSlot, htcRxBytes, htcFwIndicator);
            return false;
        }
        IOSleep(Ath10k::kHTCReadyPollMs);
        htcWaitMs += Ath10k::kHTCReadyPollMs;
    }

    htcRxCompleted = true;
    htcStatus = "htc-descriptor-invalid";

    if (desc->address != static_cast<UInt32>(htcReadyBuffer.dmaAddress()) ||
        htcRxBytes > htcReadyBuffer.length()) {
        IOLog("Ath10kHal: HTC READY descriptor invalid addr=0x%08x bytes=%u\n",
              desc->address, htcRxBytes);
        return false;
    }

    htcStatus = "htc-buffer-sync-failed";
    if (!htcReadyBuffer.syncFromDevice())
        return false;

    const auto *bytes = reinterpret_cast<const UInt8 *>(htcReadyBuffer.virtualAddress());
    htcPrefixBytes = htcRxBytes < sizeof(htcPrefix) ? htcRxBytes : sizeof(htcPrefix);
    bcopy(bytes, htcPrefix, htcPrefixBytes);

    char hex[sizeof(htcPrefix) * 3 + 1]{};
    static const char digits[] = "0123456789abcdef";
    for (UInt32 i = 0; i < htcPrefixBytes; ++i) {
        hex[i * 3]     = digits[bytes[i] >> 4];
        hex[i * 3 + 1] = digits[bytes[i] & 15];
        hex[i * 3 + 2] = ' ';
    }
    IOLog("Ath10kHal: HTC READY RX bytes=%u waited=%u ms CE1 w/r=%u/%u prefix=%s\n",
          htcRxBytes, htcWaitMs, htcRxWrite, htcRxRead, hex);

    const char *error = Ath10k::parseHTCReady(bytes, htcRxBytes, htcReady);
    if (error) {
        htcParseError = error;
        htcStatus = "htc-ready-invalid";
        IOLog("Ath10kHal: HTC READY INVALID reason=%s\n", error);
        return false;
    }

    htcReadyOk = true;
    htcStatus = "htc-ready";
    IOLog("Ath10kHal: HTC READY VERIFIED credits=%u credit-size=%u endpoints=%u extended=%s version=%u bundle-max=%u alt-credit=%u\n",
          htcReady.credits, htcReady.creditSize, htcReady.maxEndpoints,
          htcReady.extended ? "yes" : "no", htcReady.version,
          htcReady.maxBundleMessages, htcReady.altDataCreditSize);
    return true;
}

// ---------------------------------------------------------------------------
// M1-a：HTC 服务建立
//
// 移植自 Ath10kMac htcSubmitControlFrame(1377) / runHTCServiceSetup(1588)。
// HTC READY 之后 CE1 已收到一包，必须先重挂描述符才能继续接收。
// 服务顺序：HTT（关闭 credit flow）→ WMI（把 credits 放进 flags 高字节）。
// ---------------------------------------------------------------------------
bool Ath10kHal::
armRuntimeRx()
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;

    if (runtimeRxPoisoned || !cePipesProgrammed || bmiTransferUncertain)
        return false;

    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;

    if (!htcCtrlRxBuffer.allocated() &&
        !htcCtrlRxBuffer.allocate(Ath10k::kHTCReadyBufferBytes,
                                  Ath10k::kCEDescriptorRingAlign, nullptr)) {
        IOLog("Ath10kHal: runtime RX alloc failed reason=%s\n",
              htcCtrlRxBuffer.allocationFailure());
        return false;
    }

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kRxCE, snap) ||
        !validateBMIPipeStructure(kRxCE, snap)) {
        IOLog("Ath10kHal: runtime RX ERROR CE1 structure invalid\n");
        return false;
    }
    if (snap.dstWriteIndex >= entries || snap.currentDstRead >= entries ||
        snap.dstWriteIndex != snap.currentDstRead) {
        IOLog("Ath10kHal: runtime RX ERROR CE1 not idle w/r=%u/%u\n",
              snap.dstWriteIndex, snap.currentDstRead);
        return false;
    }

    // Any failure after descriptor mutation requires a target reset before retry.
    runtimeRxPoisoned = true;
    runtimeRxArmed = false;
    bzero(htcCtrlRxBuffer.virtualAddress(),
          static_cast<size_t>(htcCtrlRxBuffer.length()));
    if (!htcCtrlRxBuffer.syncForDevice())
        return false;

    runtimeRxSlot = snap.dstWriteIndex;
    runtimeRxNext = Ath10k::ceRingNext(runtimeRxSlot, entries);

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *desc = &ring[runtimeRxSlot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress());
    OSSynchronizeIO();

    if (!ceDstRings[kRxCE].syncForDevice())
        return false;

    const UInt32 doorbell = Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCEDstWriteIndex;
    UInt32 readback = 0xffffffffu;
    if (!regs.write32(doorbell, runtimeRxNext) ||
        !regs.read32(doorbell, readback) || readback != runtimeRxNext) {
        IOLog("Ath10kHal: runtime RX ERROR doorbell readback=%u expected=%u\n",
              readback, runtimeRxNext);
        return false;
    }
    runtimeRxPoisoned = false;
    runtimeRxArmed = true;
    return true;
}

// CE1 收到一包后把描述符推进到下一槽位（参考文献 htcRepostRuntimeReceive）。
bool Ath10kHal::
htcRuntimeRepostRx()
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;

    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (runtimeRxPoisoned || !cePipesProgrammed || entries == 0 ||
        !htcCtrlRxBuffer.allocated() || !ceDstRings[kRxCE].allocated() ||
        runtimeRxSlot >= entries || runtimeRxNext >= entries)
        return false;

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kRxCE, snap) ||
        !validateBMIPipeStructure(kRxCE, snap) ||
        !ceDstRings[kRxCE].syncFromDevice()) {
        IOLog("Ath10kHal: runtime RX repost ERROR 读不到 CE1 状态\n");
        ++rxRepostFailures;
        return false;
    }
    // CE1 producer/consumer indices must match the host's single outstanding
    // descriptor. A mismatch is not safely recoverable by re-arming another slot.
    if (snap.dstWriteIndex != runtimeRxNext || snap.currentDstRead >= entries) {
        ++rxRepostResyncs;
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        IOLog("Ath10kHal: runtime RX index mismatch; CE1 poisoned, reset required\\n");
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *old = &ring[runtimeRxSlot];
    if (!old->nbytes || old->address != static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress())) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        IOLog("Ath10kHal: runtime RX repost ERROR old descriptor nbytes=%u addr=0x%08x\n",
              old->nbytes, old->address);
        return false;
    }

    const UInt32 slot = runtimeRxNext;
    const UInt32 next = Ath10k::ceRingNext(slot, entries);
    // Keep poisoned until descriptor/data sync and producer-index readback pass.
    runtimeRxPoisoned = true;
    runtimeRxArmed = false;
    bzero(old, sizeof(*old));
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress());
    bzero(htcCtrlRxBuffer.virtualAddress(),
          static_cast<size_t>(htcCtrlRxBuffer.length()));
    OSSynchronizeIO();

    if (!htcCtrlRxBuffer.syncForDevice() || !ceDstRings[kRxCE].syncForDevice())
        return false;

    const UInt32 doorbell = Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCEDstWriteIndex;
    UInt32 readback = 0xffffffffu;
    if (!regs.write32(doorbell, next) ||
        !regs.read32(doorbell, readback) || readback != next)
        return false;

    runtimeRxSlot = slot;
    runtimeRxNext = next;
    runtimeRxPoisoned = false;
    runtimeRxArmed = true;
    return true;
}

bool Ath10kHal::
htcEnsureRuntimeRx()
{
    if (runtimeRxPoisoned)
        return false;
    if (runtimeRxArmed)
        return true;
    if (runtimeRxSlot == 0xffffffffu || runtimeRxNext == 0xffffffffu)
        return armRuntimeRx();
    return htcRuntimeRepostRx();
}

// 非阻塞消费 CE1 上的一个包。
// 当前只处理 HTC trailer 的信用回报；HTT/其它 HTC 消息在 M1-c 实现分发时再处理。
bool Ath10kHal::
htcRuntimePump(bool &hasPacket)
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;

    hasPacket = false;
    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (!cePipesProgrammed || entries == 0 || !htcCtrlRxBuffer.allocated() ||
        !ceDstRings[kRxCE].allocated())
        return true;

    if (!htcEnsureRuntimeRx()) {
        wmiEventStatus = "ce1-ensure-rx-failed";
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *desc = &ring[runtimeRxSlot];
    if (!ceDstRings[kRxCE].syncFromDevice()) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        wmiEventStatus = "ce1-sync-failed";
        return false;
    }
    const UInt32 bytes = desc->nbytes;
    if (desc->address != static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress()) ||
        bytes > htcCtrlRxBuffer.length()) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        wmiEventStatus = "ce1-descriptor-invalid";
        return false;
    }
    if (!bytes)
        return true;
    if (!htcCtrlRxBuffer.syncFromDevice()) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        wmiEventStatus = "ce1-buffer-sync-failed";
        return false;
    }
    hasPacket = true;
    runtimeRxArmed = false;

    // 先复制到 CPU 侧副本：下面的 net80211 回调可能重入泵并重挂同一个 DMA 缓冲，
    // 直接解析 DMA 内存会读到被 bzero 后的内容（paddr 指示会被当成全 0 丢掉）。
    const UInt32 scratchBytes = bytes < sizeof(htcPacketScratch) ? bytes
                                                                 : sizeof(htcPacketScratch);
    bcopy(htcCtrlRxBuffer.virtualAddress(), htcPacketScratch, scratchBytes);

    const auto *f = reinterpret_cast<const UInt8 *>(htcPacketScratch);

    // **先重挂再解析**：重挂会 bzero DMA 缓冲，而解析可能回调 net80211 并重入
    // 本函数。若把重挂留到解析之后，嵌套调用会先重挂、外层再重挂一次就命中
    // nbytes=0，整个 CE1 泵被判失败并停摆（真机上就是 RX 彻底中断）。
    // 副本已经在手上，这里推进描述符对解析没有任何影响。
    if (!htcRuntimeRepostRx()) {
        wmiEventStatus = "ce1-repost-failed";
        return false;
    }

    bool applied = false;
    {
        const Ath10k::CreditTrailerStats st =
            Ath10k::scanCreditTrailer(f, bytes, wmiEndpoint);
        ce1CreditRecords += st.ourEndpoint;
    }
    const char *error = Ath10k::applyHTCCreditTrailer(f, bytes, wmiCredits, applied);
    if (applied) {
        ++ce1CreditApplied;
        retryDeferredConnectionCleanupAfterCredit();
    }
    if (error) {
        wmiParseError = error;
        wmiEventStatus = "ce1-credit-invalid";
        IOLog("Ath10kHal: CE1 trailer INVALID reason=%s bytes=%u endpoint=%u\n",
              error, bytes, f[0]);
        return false;
    }
    if (f[0] != 0 || !applied) {
        // 非控制端点或非纯信用帧：当前阶段只计数与识别 HTT 类型
        ++ce1Frames;
        ce1LastEndpoint = f[0];
        ce1LastBytes = bytes;
        if (httEndpoint != 0xff && f[0] == httEndpoint && bytes >= 9) {
            ++httMessages;
            httLastType = f[8];
            handleHTTMessage(f, bytes);   // M1-d：TX 完成事件
            httLastPrefixBytes = bytes < sizeof(httLastPrefix) ? bytes
                                                              : static_cast<UInt32>(sizeof(httLastPrefix));
            for (UInt32 i = 0; i < httLastPrefixBytes; ++i)
                httLastPrefix[i] = f[i];
            UInt32 major = 0, minor = 0, type = 0xff;
            if (bytes >= 12 &&
                Ath10k::parseHTTVersionReply(f, bytes, httEndpoint, major, minor, type) == nullptr) {
                httVersionReceived = true;
                httVersionMajor = major;
                httVersionMinor = minor;
                IOLog("Ath10kHal: HTT VERSION reply %u.%u\n", major, minor);
            }
        }
        IOLog("Ath10kHal: CE1 frame endpoint=%u bytes=%u flags=0x%02x type=%u（暂不解析）\n",
              f[0], bytes, f[1], bytes >= 9 ? f[8] : 0xffu);
    }
    IOLog("Ath10kHal: CE1 frame endpoint=%u bytes=%u credit-returned=%s credits=%u/%u outstanding=%u\n",
          f[0], bytes, applied ? "yes" : "no",
          wmiCredits.available, wmiCredits.total, wmiCredits.outstanding);

    return true;
}

bool Ath10kHal::
htcSubmitControlFrame(const UInt8 *request, UInt32 requestBytes,
                      UInt16 expectedMessageId,
                      UInt8 *response, UInt32 &responseBytes)
{
    static constexpr UInt32 kTxCE = Ath10k::kBMICENumToTarget;
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;

    if (htcControlTxPoisoned) {
        responseBytes = 0;
        htcServiceStatus = "control-tx-poisoned";
        IOLog("Ath10kHal: HTC ctrl BLOCKED (CE0 TX ownership uncertain; target reset required)\\n");
        return false;
    }

    const UInt32 responseCapacity = responseBytes;
    responseBytes = 0;
    htcCtrlLastWaitMs = 0;

    if (!request || requestBytes < Ath10k::kHTCHeaderBytes ||
        requestBytes > Ath10k::kHTCControlMaxBytes ||
        !response || responseCapacity == 0 ||
        responseCapacity > Ath10k::kHTCControlMaxBytes ||
        !cePipesProgrammed || !htcReadyOk) {
        IOLog("Ath10kHal: HTC ctrl ERROR invalid arguments\n");
        return false;
    }

    if (!htcControlBuffer.allocated() &&
        !htcControlBuffer.allocate(Ath10k::kHTCControlMaxBytes,
                                   Ath10k::kCEDescriptorRingAlign, nullptr)) {
        IOLog("Ath10kHal: HTC ctrl ERROR buffer alloc\n");
        return false;
    }

    // 每次交换前确保 CE1 已挂描述符
    if (!htcEnsureRuntimeRx()) {
        htcServiceStatus = "runtime-rx-arm-failed";
        return false;
    }

    const UInt32 txEntries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    const UInt32 rxEntries = Ath10k::kCEHostConfig[kRxCE].dstEntries;

    Ath10k::CESnapshot txBefore{};
    Ath10k::CESnapshot rxBefore{};
    const bool txSnapshotOk = Ath10k::readCESnapshot(regs, kTxCE, txBefore);
    const bool rxSnapshotOk = Ath10k::readCESnapshot(regs, kRxCE, rxBefore);
    const bool txStructureOk = txSnapshotOk && validateBMIPipeStructure(kTxCE, txBefore);
    const bool rxStructureOk = rxSnapshotOk && validateBMIPipeStructure(kRxCE, rxBefore);
    if (!rxSnapshotOk || !rxStructureOk ||
        (rxSnapshotOk && rxBefore.dstWriteIndex != runtimeRxNext)) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        IOLog("Ath10kHal: HTC ctrl ERROR CE1 ring state invalid; RX poisoned\n");
        return false;
    }
    if (!txStructureOk || txBefore.srcWriteIndex >= txEntries ||
        txBefore.currentSrcRead >= txEntries ||
        txBefore.srcWriteIndex != txBefore.currentSrcRead) {
        IOLog("Ath10kHal: HTC ctrl ERROR CE0 ring state invalid\n");
        return false;
    }

    auto *txRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    auto *rxRing = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());

    if (!ceDstRings[kRxCE].syncFromDevice() ||
        rxRing[runtimeRxSlot].nbytes != 0 ||
        rxRing[runtimeRxSlot].address != static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress())) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        IOLog("Ath10kHal: HTC ctrl ERROR RX descriptor not clean; CE1 poisoned\n");
        return false;
    }

    bzero(htcControlBuffer.virtualAddress(),
          static_cast<size_t>(htcControlBuffer.length()));
    bcopy(request, htcControlBuffer.virtualAddress(), requestBytes);
    // endpoint 0 的序号从 0 开始，每次交换递增
    reinterpret_cast<UInt8 *>(htcControlBuffer.virtualAddress())[5] =
        static_cast<UInt8>(htcCtrlTxCount);
    if (!htcControlBuffer.syncForDevice())
        return false;

    const UInt32 txSlot = txBefore.srcWriteIndex;
    const UInt32 txNext = Ath10k::ceRingNext(txSlot, txEntries);
    auto *txDesc = &txRing[txSlot];
    bzero(txDesc, sizeof(*txDesc));
    txDesc->address = static_cast<UInt32>(htcControlBuffer.dmaAddress());
    txDesc->nbytes  = static_cast<UInt16>(requestBytes);
    txDesc->flags   = 0;   // HTC 的 transfer_id 是 endpoint 0，不是 BMI 匿名元数据
    OSSynchronizeIO();

    // Descriptor memory has been modified. A failed ring sync does not prove
    // the staged descriptor is invisible to the device, so quarantine CE0 now.
    htcControlTxPoisoned = true;
    if (!ceSrcRings[kTxCE].syncForDevice()) {
        htcServiceStatus = "control-descriptor-sync-poisoned";
        return false;
    }

    const UInt32 txBase = Ath10k::ceBaseAddress(kTxCE);
    const UInt32 rxBase = Ath10k::ceBaseAddress(kRxCE);

    // 从发布前开始熔断：门铃写入/回读失败时无法证明 target 是否已取得该 buffer。
    UInt32 txWrite = 0xffffffffu;
    if (!regs.write32(txBase + Ath10k::kCESrcWriteIndex, txNext) ||
        !regs.read32(txBase + Ath10k::kCESrcWriteIndex, txWrite) || txWrite != txNext) {
        htcServiceStatus = "control-submit-failed";
        return false;
    }

    UInt32 waitedMs = 0;
    UInt32 srcRead = 0xffffffffu;
    UInt32 dstRead = 0xffffffffu;
    UInt16 completedBytes = 0;
    bool txDone = false;
    bool rxDone = false;

    for (;;) {
        htcCtrlLastWaitMs = waitedMs;
        OSSynchronizeIO();

        if (!regs.read32(txBase + Ath10k::kCECurrentSrcRead, srcRead) ||
            !regs.read32(rxBase + Ath10k::kCECurrentDstRead, dstRead) ||
            srcRead >= txEntries || dstRead >= rxEntries) {
            runtimeRxPoisoned = true;
            runtimeRxArmed = false;
            htcServiceStatus = "control-mmio-failed";
            return false;
        }
        if (!ceDstRings[kRxCE].syncFromDevice()) {
            runtimeRxPoisoned = true;
            runtimeRxArmed = false;
            htcServiceStatus = "control-rx-sync-failed";
            return false;
        }

        txDone = ((srcRead & (txEntries - 1u)) == txNext);
        if (txDone)
            htcControlTxPoisoned = false; // CE0 已消费，控制 TX buffer 可安全复用
        completedBytes = rxRing[runtimeRxSlot].nbytes;
        rxDone = (completedBytes != 0);

        if (txDone && rxDone)
            break;

        if (waitedMs >= Ath10k::kHTCServiceTimeoutMs) {
            if (!txDone)
                htcControlTxPoisoned = true;
            if (!rxDone) {
                runtimeRxPoisoned = true;
                runtimeRxArmed = false;
            }
            htcServiceStatus = "control-timeout";
            IOLog("Ath10kHal: HTC ctrl TIMEOUT waited=%u ms tx=%u/%u rx=%u bytes=%u\n",
                  waitedMs, srcRead, txNext, dstRead, completedBytes);
            return false;
        }
        IOSleep(Ath10k::kHTCServicePollMs);
        waitedMs += Ath10k::kHTCServicePollMs;
    }

    ++htcCtrlTxCount;
    ++htcCtrlRxCount;
    runtimeRxArmed = false;   // 本槽位的包已被消费，下一次由 repost 推进

    if (!htcCtrlRxBuffer.syncFromDevice()) {
        runtimeRxPoisoned = true;
        runtimeRxArmed = false;
        return false;
    }

    const auto *bytes = reinterpret_cast<const UInt8 *>(htcCtrlRxBuffer.virtualAddress());
    if (completedBytes > responseCapacity) {
        htcServiceStatus = "control-response-too-large";
        return false;
    }
    bcopy(bytes, response, completedBytes);
    responseBytes = completedBytes;

    // 校验响应消息号
    if (completedBytes < Ath10k::kHTCHeaderBytes + 2 ||
        Ath10k::htcReadLE16(bytes + Ath10k::kHTCHeaderBytes) != expectedMessageId) {
        htcServiceStatus = "control-unexpected-message";
        IOLog("Ath10kHal: HTC ctrl unexpected message id (wanted %u)\n", expectedMessageId);
        return false;
    }

    IOLog("Ath10kHal: HTC ctrl exchange ok tx=%u rx=%u waited=%u ms\n",
          requestBytes, completedBytes, htcCtrlLastWaitMs);
    return true;
}

bool Ath10kHal::
runHTCServiceSetup()
{
    htcServicesOk = false;
    htcServiceStatus = "not-run";
    wmiEndpoint = httEndpoint = 0xff;
    wmiMaxMessageSize = httMaxMessageSize = 0;
    htcCtrlTxCount = htcCtrlRxCount = 0;
    runtimeRxSlot = runtimeRxNext = 0xffffffffu;

    if (!htcReadyOk || !htcReady.maxEndpoints || !htcReady.credits ||
        htcReady.credits > 255 || !cePipesProgrammed) {
        htcServiceStatus = "prerequisite-mismatch";
        IOLog("Ath10kHal: HTC setup BLOCKED ready=%d endpoints=%u credits=%u\n",
              (int)htcReadyOk, htcReady.maxEndpoints, htcReady.credits);
        return false;
    }

    UInt8 frame[Ath10k::kHTCControlMaxBytes]{};
    UInt8 response[Ath10k::kHTCControlMaxBytes]{};

    // ---- 1) HTT 服务（关闭 credit flow）----
    htcServiceStatus = "htt-connect-failed";
    const UInt16 httService = static_cast<UInt16>(Ath10k::kSvcHTTData);
    UInt32 reqBytes = Ath10k::buildHTCConnectServiceFrame(
        frame, sizeof(frame), httService,
        static_cast<UInt16>(Ath10k::kHTCConnFlagDisableCreditFlow));
    UInt32 respBytes = sizeof(response);
    if (!reqBytes ||
        !htcSubmitControlFrame(frame, reqBytes, Ath10k::kHTCMessageConnectServiceResponse,
                               response, respBytes)) {
        IOLog("Ath10kHal: HTC service HTT connect FAILED\n");
        return false;
    }

    Ath10k::HTCServiceInfo httInfo{};
    const char *httError = Ath10k::parseHTCConnectServiceResponse(
        response, respBytes, httService, htcReady.maxEndpoints, httInfo);
    if (httError) {
        htcServiceStatus = httError;
        IOLog("Ath10kHal: HTC service HTT INVALID reason=%s status=%u endpoint=%u\n",
              httError, httInfo.status, httInfo.endpoint);
        return false;
    }
    httEndpoint = httInfo.endpoint;
    httMaxMessageSize = httInfo.maxMessageSize;
    IOLog("Ath10kHal: HTC service HTT READY endpoint=%u max=%u\n",
          httEndpoint, httMaxMessageSize);

    // ---- 2) WMI 服务（credits 放在 flags 高字节）----
    htcServiceStatus = "wmi-connect-failed";
    const UInt16 wmiService = static_cast<UInt16>(Ath10k::kSvcWMIControl);
    reqBytes = Ath10k::buildHTCConnectServiceFrame(
        frame, sizeof(frame), wmiService,
        static_cast<UInt16>(htcReady.credits << 8));
    respBytes = sizeof(response);
    if (!reqBytes ||
        !htcSubmitControlFrame(frame, reqBytes, Ath10k::kHTCMessageConnectServiceResponse,
                               response, respBytes)) {
        IOLog("Ath10kHal: HTC service WMI connect FAILED\n");
        return false;
    }

    Ath10k::HTCServiceInfo wmiInfo{};
    const char *wmiError = Ath10k::parseHTCConnectServiceResponse(
        response, respBytes, wmiService, htcReady.maxEndpoints, wmiInfo);
    if (wmiError) {
        htcServiceStatus = wmiError;
        IOLog("Ath10kHal: HTC service WMI INVALID reason=%s status=%u endpoint=%u\n",
              wmiError, wmiInfo.status, wmiInfo.endpoint);
        return false;
    }
    wmiEndpoint = wmiInfo.endpoint;
    wmiMaxMessageSize = wmiInfo.maxMessageSize;

    if (wmiEndpoint == httEndpoint) {
        htcServiceStatus = "duplicate-service-endpoint";
        IOLog("Ath10kHal: HTC service ERROR duplicate endpoint %u\n", wmiEndpoint);
        return false;
    }

    htcServicesOk = true;
    htcServiceStatus = "services-connected";
    IOLog("Ath10kHal: HTC SERVICES READY wmi-endpoint=%u max=%u htt-endpoint=%u max=%u tx=%u rx=%u\n",
          wmiEndpoint, wmiMaxMessageSize, httEndpoint, httMaxMessageSize,
          htcCtrlTxCount, htcCtrlRxCount);
    return true;
}

// ---------------------------------------------------------------------------
// M1-b1：WMI bootstrap（CE2 接收 + SETUP_COMPLETE + SERVICE_READY）
//
// Ath10kMac 的 Ath10kWMI.hpp 依赖 Ath10kConnection.hpp（整个自研 802.11 状态机），
// 我们不引入它，只按 Linux WMI TLV ABI 抽取 bootstrap 必需部分。
// ---------------------------------------------------------------------------
bool Ath10kHal::
armWmiRx()
{
    static constexpr UInt32 kRxCE = 2;   // WMI T2H

    if (wmiRxPoisoned)
        return false;
    wmiRxArmed = false;
    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (!cePipesProgrammed || entries == 0 || !ceDstRings[kRxCE].allocated())
        return false;

    if (!wmiRxBuffer.allocated() &&
        !wmiRxBuffer.allocate(Ath10k::kWMIRxBytes, Ath10k::kCEDescriptorRingAlign,
                              nullptr)) {
        IOLog("Ath10kHal: WMI RX alloc failed reason=%s\n", wmiRxBuffer.allocationFailure());
        return false;
    }

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kRxCE, snap) ||
        !validateBMIPipeStructure(kRxCE, snap) ||
        snap.dstWriteIndex >= entries || snap.currentDstRead >= entries ||
        snap.dstWriteIndex != snap.currentDstRead) {
        IOLog("Ath10kHal: WMI RX ERROR CE2 not idle w/r=%u/%u\n",
              snap.dstWriteIndex, snap.currentDstRead);
        return false;
    }

    bzero(wmiRxBuffer.virtualAddress(), static_cast<size_t>(wmiRxBuffer.length()));
    if (!wmiRxBuffer.syncForDevice())
        return false;

    wmiRxSlot = snap.dstWriteIndex;
    wmiRxNext = Ath10k::ceRingNext(wmiRxSlot, entries);

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *desc = &ring[wmiRxSlot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(wmiRxBuffer.dmaAddress());
    OSSynchronizeIO();

    if (!ceDstRings[kRxCE].syncForDevice()) {
        wmiRxPoisoned = true;
        return false;
    }

    const UInt32 doorbell = Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCEDstWriteIndex;
    UInt32 readback = 0xffffffffu;
    if (!regs.write32(doorbell, wmiRxNext) ||
        !regs.read32(doorbell, readback) || readback != wmiRxNext) {
        wmiRxPoisoned = true;
        IOLog("Ath10kHal: WMI RX ERROR doorbell readback=%u expected=%u\n",
              readback, wmiRxNext);
        return false;
    }
    IOLog("Ath10kHal: WMI RX ARMED CE2 slot=%u next=%u bytes=%u dma=0x%08x\n",
          wmiRxSlot, wmiRxNext, Ath10k::kWMIRxBytes,
          static_cast<UInt32>(wmiRxBuffer.dmaAddress()));
    wmiRxArmed = true;
    return true;
}

// 收到一包后把 CE2 描述符推进到下一个槽位。
// 与首次 arm 的区别：此时 dstWriteIndex 已经等于上一次 doorbell 值，
// 旧描述符带 nbytes，必须清掉再复用。
bool Ath10kHal::
wmiRepostRx()
{
    static constexpr UInt32 kRxCE = 2;

    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (!cePipesProgrammed || entries == 0 || !wmiRxBuffer.allocated() ||
        wmiRxSlot >= entries || wmiRxNext >= entries)
        return false;

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kRxCE, snap) ||
        !validateBMIPipeStructure(kRxCE, snap) ||
        snap.dstWriteIndex != wmiRxNext || snap.currentDstRead >= entries ||
        !ceDstRings[kRxCE].syncFromDevice()) {
        wmiRxPoisoned = true;
        IOLog("Ath10kHal: WMI RX repost ERROR CE2 state w/r=%u/%u expected-next=%u\n",
              snap.dstWriteIndex, snap.currentDstRead, wmiRxNext);
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *old = &ring[wmiRxSlot];
    if (!old->nbytes || old->address != static_cast<UInt32>(wmiRxBuffer.dmaAddress())) {
        wmiRxPoisoned = true;
        IOLog("Ath10kHal: WMI RX repost ERROR old descriptor nbytes=%u addr=0x%08x\n",
              old->nbytes, old->address);
        return false;
    }

    const UInt32 slot = wmiRxNext;
    const UInt32 next = Ath10k::ceRingNext(slot, entries);
    bzero(old, sizeof(*old));
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(wmiRxBuffer.dmaAddress());
    bzero(wmiRxBuffer.virtualAddress(), static_cast<size_t>(wmiRxBuffer.length()));
    OSSynchronizeIO();

    if (!wmiRxBuffer.syncForDevice() || !ceDstRings[kRxCE].syncForDevice()) {
        wmiRxPoisoned = true;
        return false;
    }

    const UInt32 doorbell = Ath10k::ceBaseAddress(kRxCE) + Ath10k::kCEDstWriteIndex;
    UInt32 readback = 0xffffffffu;
    if (!regs.write32(doorbell, next) ||
        !regs.read32(doorbell, readback) || readback != next) {
        wmiRxPoisoned = true;
        IOLog("Ath10kHal: WMI RX repost ERROR doorbell readback=%u expected=%u\n",
              readback, next);
        return false;
    }
    wmiRxSlot = slot;
    wmiRxNext = next;
    wmiRxArmed = true;
    return true;
}

// 保证 CE2 已挂描述符：首次 arm，收到事件后 repost。
bool Ath10kHal::
wmiEnsureRxArmed()
{
    // M1d119：wmiSubmitAndReclaim() 会在泵外调用本函数；CE2 描述符与
    // wmiRxBuffer 只能由泵 owner 修改。若别的线程正在泵，它已经负责 arm/
    // repost，这里直接返回 true，绝不再并发触碰同一个 IODMACommand。
    if (!wmiPumpStateLock) {
        wmiEventStatus = "wmi-pump-lock-unavailable";
        return false;
    }
    if (wmiRxPoisoned)
        return false;
    if (!wmiPumpEnter()) {
        ++wmiPumpBusySkips;
        // The active owner may have discovered an RX ownership failure just
        // before releasing the gate. Recheck the poison latch before allowing
        // a new WMI command to rely on the receive path.
        return !wmiRxPoisoned;
    }
    const bool ok = wmiEnsureRxArmedLocked();
    wmiPumpExit();
    return ok;
}

bool Ath10kHal::
wmiEnsureRxArmedLocked()
{
    if (wmiRxPoisoned)
        return false;
    if (wmiRxArmed)
        return true;
    if (wmiRxSlot == 0xffffffffu || wmiRxNext == 0xffffffffu)
        return armWmiRx();
    return wmiRepostRx();
}

bool Ath10kHal::
htcSendControlFrame(const UInt8 *frame, UInt32 bytes)
{
    static constexpr UInt32 kTxCE = Ath10k::kBMICENumToTarget;

    // This one-way SETUP_COMPLETE path shares CE0 and its DMA buffer with
    // htcSubmitControlFrame(). It must obey the same single-owner poison gate.
    if (htcControlTxPoisoned) {
        htcServiceStatus = "control-tx-poisoned";
        return false;
    }
    if (!frame || bytes < Ath10k::kHTCHeaderBytes ||
        bytes > Ath10k::kHTCControlMaxBytes || !cePipesProgrammed)
        return false;

    if (!htcControlBuffer.allocated() &&
        !htcControlBuffer.allocate(Ath10k::kHTCControlMaxBytes,
                                   Ath10k::kCEDescriptorRingAlign, nullptr))
        return false;

    const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kTxCE, snap) ||
        !validateBMIPipeStructure(kTxCE, snap) ||
        snap.srcWriteIndex >= entries || snap.currentSrcRead >= entries ||
        snap.srcWriteIndex != snap.currentSrcRead)
        return false;

    bzero(htcControlBuffer.virtualAddress(),
          static_cast<size_t>(htcControlBuffer.length()));
    bcopy(frame, htcControlBuffer.virtualAddress(), bytes);
    reinterpret_cast<UInt8 *>(htcControlBuffer.virtualAddress())[5] =
        static_cast<UInt8>(htcCtrlTxCount);
    if (!htcControlBuffer.syncForDevice())
        return false;

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    const UInt32 slot = snap.srcWriteIndex;
    const UInt32 next = Ath10k::ceRingNext(slot, entries);
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(htcControlBuffer.dmaAddress());
    desc->nbytes  = static_cast<UInt16>(bytes);
    desc->flags   = 0;
    OSSynchronizeIO();

    // Descriptor memory has been modified. A failed ring sync does not prove
    // the staged descriptor is invisible to the device, so quarantine CE0.
    htcControlTxPoisoned = true;
    if (!ceSrcRings[kTxCE].syncForDevice()) {
        htcServiceStatus = "control-descriptor-sync-poisoned";
        return false;
    }

    const UInt32 base = Ath10k::ceBaseAddress(kTxCE);
    UInt32 write = 0xffffffffu;
    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, next) ||
        !regs.read32(base + Ath10k::kCESrcWriteIndex, write) || write != next) {
        htcServiceStatus = "control-doorbell-poisoned";
        return false;
    }

    ++htcCtrlTxCount;

    // 只等 CE0 消费完，不等响应（事件会从 CE2 来）。
    // Only an in-range consumer index matching this exact next slot releases
    // the buffer for reuse; read errors, sentinels and timeout retain poison.
    UInt32 waited = 0;
    for (;;) {
        OSSynchronizeIO();
        UInt32 srcRead = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead) ||
            srcRead == 0xffffffffu || srcRead == 0xdeadbeefu ||
            srcRead >= entries) {
            htcServiceStatus = "control-consumer-index-invalid";
            return false;
        }
        if (srcRead == next) {
            htcControlTxPoisoned = false;
            return true;
        }
        if (waited >= Ath10k::kHTCServiceTimeoutMs) {
            htcServiceStatus = "control-tx-timeout-poisoned";
            IOLog("Ath10kHal: HTC TX-only TIMEOUT src=%u next=%u\n", srcRead, next);
            return false;
        }
        IOSleep(Ath10k::kHTCServicePollMs);
        waited += Ath10k::kHTCServicePollMs;
    }
}
// 读并发布 FW_INDICATOR。EVENT_PENDING 置位表示固件已崩溃/断言。
bool Ath10kHal::
sampleFirmwareIndicator()
{
    UInt32 value = 0xffffffffu;
    if (!regs.read32(Ath10k::kQca6174RegisterLayout.fwIndicatorAddress, value)) {
        wmiEventStatus = "fw-indicator-read-failed";
        return false;
    }
    // M1d44：PCIe 读失败 / SOC 睡眠时的哨兵值（0xffffffff、0xdeadbeef）低字节
    // 恰好带 bit0，过去会被当成"固件断言"，继而让整条 WMI 泵永久失败。
    // 这类值只记录、不判崩溃，也不致命。
    if (value == 0xffffffffu || value == 0xdeadbeefu) {
        fwIndicator = value;
        wmiEventStatus = "fw-indicator-unreadable";
        return true;
    }
    fwIndicator = value;
    const bool pending = (value & Ath10k::kFwIndicatorEventPending) != 0;

    // 首次采样作为基线：若启动时该位就是 1，更可能是上一轮的陈旧值，
    // 只记录不中断；只有"启动后才翻转"才判定为固件崩溃。
    if (fwIndicatorBaseline == 0xffffffffu) {
        fwIndicatorBaseline = value;
        if (pending)
            IOLog("Ath10kHal: FW_INDICATOR 在基线中已带 EVENT_PENDING=0x%08x（继续观察）\n",
                  value);
        return true;
    }
    if (!pending) {
        fwPendingSamples = 0;
        return true;
    }
    if (fwIndicatorBaseline & Ath10k::kFwIndicatorEventPending)
        return true;                       // 基线本来就带该位，不作为崩溃
    // 连续两次采样都置位才判定：单次瞬时读不作数
    if (++fwPendingSamples < 2)
        return true;
    fwCrashValue = value;
    if (!firmwareCrash)
        ++fwCrashCount;                    // M1d62：只在首次判定时计数
    firmwareCrash = true;
    wmiEventStatus = "firmware-crash";
    IOLog("Ath10kHal: FIRMWARE CRASH indicated fw-indicator=0x%08x (baseline 0x%08x, samples=%u)\n",
          value, fwIndicatorBaseline, fwPendingSamples);
    return false;
}

// 非阻塞推进一次 WMI 管线：
//   - CE1：先收信用回报（固件常在控制端点上归还 WMI 信用）
//   - CE2：有一个 WMI 事件就解析并合并状态
//   - 同时检查 FW_INDICATOR，固件崩溃立即失败
// 返回 false 表示不可恢复错误（wmiEventStatus / wmiParseError 已写入原因）。
bool Ath10kHal::
wmiPumpEnter()
{
    if (!wmiPumpStateLock) {
        wmiEventStatus = "wmi-pump-lock-unavailable";
        return false;
    }
    const UInt64 self = reinterpret_cast<UInt64>(current_thread());
    IOSimpleLockLock(wmiPumpStateLock);
    const bool entered = Ath10k::pumpGateEnter(wmiPumpGate, self);
    IOSimpleLockUnlock(wmiPumpStateLock);
    return entered;
}

void Ath10kHal::
wmiPumpExit()
{
    if (!wmiPumpStateLock)
        return;
    const UInt64 self = reinterpret_cast<UInt64>(current_thread());
    IOSimpleLockLock(wmiPumpStateLock);
    Ath10k::pumpGateExit(wmiPumpGate, self);
    IOSimpleLockUnlock(wmiPumpStateLock);
}

// M1d119：CE2/wmiRxBuffer 只允许一个线程同时进出。
// RX 泵、扫描/连接 worker、TX service 以前会并发调用本函数：两个线程同时
// 在 wmiRepostRx() 里推进同一个 CE2 描述符并 synchronize 同一个 IODMACommand，
// 真机两次 panic 都是 IODMACommand::segmentOp ← syncFromDevice ← wmiPumpOnce。
// 非 owner 线程立即返回（不睡眠、不抢 joinLock），由 owner 继续处理事件；
// owner 同线程重入允许（EAPOL → net80211 → set_key → wmiSubmitAndReclaim）。
bool Ath10kHal::
wmiPumpOnce(bool &gotEvent, bool *pumpBusy, bool *ce1BudgetExhausted)
{
    gotEvent = false;
    if (pumpBusy)
        *pumpBusy = false;
    if (ce1BudgetExhausted)
        *ce1BudgetExhausted = false;
    if (shuttingDown)
        return false;
    if (!wmiPumpStateLock) {
        wmiEventStatus = "wmi-pump-lock-unavailable";
        return false;
    }
    if (!wmiPumpEnter()) {
        ++wmiPumpBusySkips;
        if (pumpBusy)
            *pumpBusy = true;
        return true;
    }
    const bool ok = wmiPumpOnceBody(gotEvent, ce1BudgetExhausted);
    wmiPumpExit();
    return ok;
}

bool Ath10kHal::
wmiPumpOnceBody(bool &gotEvent, bool *ce1BudgetExhausted)
{
    static constexpr UInt32 kRxCE = 2;

    ++wmiPumpCalls;
    gotEvent = false;
    if (ce1BudgetExhausted)
        *ce1BudgetExhausted = false;
    if (!sampleFirmwareIndicator())
        return false;

    // Connection callbacks cannot mutate the A-MSDU accumulator directly:
    // they may run outside the WMI pump. Consume their reset request here,
    // under the single RX owner, before retrying queued PADDR entries.
    bool resetRxAmsdu = false;
    if (wmiPumpStateLock) {
        IOSimpleLockLock(wmiPumpStateLock);
        resetRxAmsdu = rxAmsduResetPending;
        rxAmsduResetPending = false;
        IOSimpleLockUnlock(wmiPumpStateLock);
    }
    if (resetRxAmsdu)
        discardPendingRxAmsduGroup();

    // Retry buffers returned by explicit PADDR before DONE became visible.
    // This executes inside the WMI pump's serialized ownership gate.
    retryPendingRxPaddr();

    // CE1 可能积压多包 trailer，最多取两包，避免饿死 CE2。若两次都
    // 读到包，则该预算可能截断当前 backlog，peer teardown 不可用空快照。
    bool ce1BudgetWasExhausted = true;
    for (UInt32 i = 0; i < 2; ++i) {
        bool hasPacket = false;
        if (!htcRuntimePump(hasPacket))
            return false;
        if (hasPacket)
            gotEvent = true; // CE1/HTT traffic is activity even without a CE2 WMI event.
        if (!hasPacket) {
            ce1BudgetWasExhausted = false;
            break;
        }
    }
    if (ce1BudgetExhausted)
        *ce1BudgetExhausted = ce1BudgetWasExhausted;

    if (!wmiEnsureRxArmed()) {
        wmiEventStatus = "wmi-rx-arm-failed";
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    auto *desc = &ring[wmiRxSlot];
    if (!ceDstRings[kRxCE].syncFromDevice()) {
        wmiRxPoisoned = true;
        wmiEventStatus = "wmi-rx-sync-failed";
        return false;
    }
    const UInt32 bytes = desc->nbytes;
    if (!bytes)
        return true;   // 尚无事件

    if (desc->address != static_cast<UInt32>(wmiRxBuffer.dmaAddress()) ||
        bytes > wmiRxBuffer.length()) {
        wmiRxPoisoned = true;
        wmiEventStatus = "wmi-descriptor-invalid";
        return false;
    }
    if (!wmiRxBuffer.syncFromDevice()) {
        wmiRxPoisoned = true;
        wmiEventStatus = "wmi-rx-buffer-sync-failed";
        return false;
    }
    wmiRxArmed = false;
    wmiRxBytes = bytes;

    const auto *f = reinterpret_cast<const UInt8 *>(wmiRxBuffer.virtualAddress());
    ++wmiFramesRead;

    // HTC 信用取证：先看这一帧里到底有没有属于我们的信用记录，
    // 再看 applyHTCCreditTrailer 是否真的入账。
    {
        const Ath10k::CreditTrailerStats st =
            Ath10k::scanCreditTrailer(f, bytes, wmiEndpoint);
        wmiCreditRecords += st.ourEndpoint;
        wmiCreditForeign += st.foreignEndpoint;
        wmiCreditMalformed += st.malformed;
    }

    const char *error = Ath10k::parseWMIEvent(f, bytes, wmiEndpoint, wmiCredits, wmiEvent);
    if (error) {
        wmiParseError = error;
        wmiParseLastError = error;
        // 与信用相关的错误单独计数（H1/H3 的判据）
        if (strncmp(error, "htc-credit", 10) == 0 ||
            strncmp(error, "wmi-credit", 10) == 0)
            ++wmiCreditRejects;
        wmiEventStatus = "wmi-event-invalid";
        UInt32 id = bytes >= 12 ? (Ath10k::wmiReadLE32(f + 8) & 0x00ffffffu) : 0;
        IOLog("Ath10kHal: WMI event PARSE ERROR reason=%s bytes=%u id=%u\n",
              error, bytes, id);
        return false;
    }

    if (wmiEvent.creditsReturned) {
        ++wmiCreditApplied;
        retryDeferredConnectionCleanupAfterCredit();
    }

    if (wmiEvent.trailerOnly) {
        IOLog("Ath10kHal: WMI credit-only frame bytes=%u credits=%u/%u outstanding=%u\n",
              bytes, wmiCredits.available, wmiCredits.total, wmiCredits.outstanding);
        return true;   // 纯信用回报，不算事件
    }

    // M1d79：echo 回复在本函数里**常驻记账**，而不是只在 runWMIEchoBarrier 的
    // 等待循环里比对。参考实现 Ath10kWMI.hpp:752 就是在解析器里置
    // `echo->replyReceived=true`，谁调用解析器都一样。
    // 真机证据：回复与信用回报同帧，回收循环会先消费掉这帧并丢弃事件 id。
    if (wmiEvent.id == Ath10k::kWmiEchoEventId) {
        ++wmiEchoReplies;
        wmiEchoReplySeen = true;
        if (bytes >= 20 &&
            Ath10k::wmiReadLE32(f + 16) == Ath10k::kWmiConnBarrierCookie)
            ++connectionBarrierReplies;
    }

    // 扫描事件与管理帧由 parseWMIScanEvent 二次解析（parseWMIEvent 只做信封校验）
    if (wmiEvent.id == Ath10k::kWmiScanEventId || wmiEvent.id == Ath10k::kWmiMgmtRxEventId) {
        const char *scanError = Ath10k::parseWMIScanEvent(f, bytes, wmiEvent.id, scanInfo);
        if (scanError) {
            wmiParseError = scanError;
            wmiEventStatus = "scan-event-invalid";
            IOLog("Ath10kHal: SCAN event PARSE ERROR reason=%s bytes=%u id=%u\n",
                  scanError, bytes, wmiEvent.id);
            return false;
        }
        applyScanInfo();
    }

    wmiEventRawBytes = bytes < sizeof(wmiEventRaw) ? bytes : sizeof(wmiEventRaw);
    bcopy(f, wmiEventRaw, wmiEventRawBytes);

    // M1d119：VDEV_START_RESP 由**当前持有泵门的线程**记账，不能只在
    // waitForVdevStartReply() 的等待循环里识别；否则连接 worker 不是 owner 时
    // 会永远看不到事件。布局：HTC 8 + cmd 4 + TLV hdr 4，status 在 +28。
    if (wmiEvent.id == Ath10k::kWmiVdevStartRespEventId) {
        ++vdevStartReplyEvents;
        vdevStartReplied = true;
        vdevStartStatus = wmiEventRawBytes >= 32
                              ? Ath10k::wmiReadLE32(wmiEventRaw + 28)
                              : 0xffffffffu;
    }
    if (wmiEvent.id == Ath10k::kWmiVdevStoppedEventId) {
        ++vdevStopReplyEvents;
        vdevStopReplied = true;
        // A late stopped event after a previous timeout must restart cleanup.
        if (vdevStopIssued && !shuttingDown) {
            markConnectionCleanupPending();
            scheduleJoinWork();
        }
    }

    // M1d58：PEER_STATE 事件（0x6005，参考实现标注为 informational）。
    // 它证明固件已经认可这个 peer，是 PEER_ASSOC 生效的间接证据。
    if (wmiEvent.id == Ath10k::kWmiPeerStateEventId && bytes >= 24) {
        ++peerStateEvents;
        peerStateFlags = Ath10k::wmiReadLE32(f + 20);
        IOLog("Ath10kHal: PEER_STATE flags=0x%08x\n", peerStateFlags);
    }

    gotEvent = true;
    wmiApplyEvent();
    return true;
}


// 把解析结果合并进 HAL 状态（跨事件累积，不在每条事件上清零）。
void Ath10kHal::
wmiApplyEvent()
{
    const Ath10k::WMIEventInfo &e = wmiEvent;

    wmiEventId = e.id;
    wmiEvtPrefixBytes = e.prefixBytes < sizeof(wmiEvtPrefix) ? e.prefixBytes
                                                             : static_cast<UInt32>(sizeof(wmiEvtPrefix));
    bcopy(e.prefix, wmiEvtPrefix, wmiEvtPrefixBytes);

    if (e.serviceAvailable) {
        wmiServiceAvailable = true;
        wmiServiceBits = e.availableBits;
        for (UInt32 i = 0; i < 4; ++i)
            wmiServiceBitmap[i] = e.availableBitmap[i];
        IOLog("Ath10kHal: WMI SERVICE_AVAILABLE bits=%u bitmap=%08x %08x %08x %08x\n",
              e.availableBits, e.availableBitmap[0], e.availableBitmap[1],
              e.availableBitmap[2], e.availableBitmap[3]);
    }

    if (e.serviceReady) {
        wmiServiceReady = true;
        wmiBoot = e;                       // INIT 的输入快照
        wmiFwBuild = e.fwBuild;
        wmiAbiPresent = e.abiPresent;
        for (UInt32 i = 0; i < 6; ++i)
            wmiAbi[i] = e.abi[i];
        wmiRfChains = e.rfChains;
        wmiMemoryRequests = e.memoryRequests;
        wmiServiceBitmapPresent = e.serviceBitmapPresent;
        for (UInt32 i = 0; i < 32; ++i)
            wmiServiceBitmapFull[i] = e.serviceBitmap[i];
        wmiRegCapsPresent = e.regCapsPresent;
        for (UInt32 i = 0; i < 9; ++i)
            wmiRegCaps[i] = e.regCaps[i];
        IOLog("Ath10kHal: WMI SERVICE_READY build=0x%08x abi=0x%08x chains=%u mem-reqs=%u reg-caps=%s bytes=%u\n",
              e.fwBuild, e.abi[0], e.rfChains, e.memoryRequests,
              e.regCapsPresent ? "yes" : "no", e.bytes);
    }

    if (e.ready) {
        wmiReadyEventReceived = true;
        wmiReadyStatus = e.readyStatus;
        if (e.macValid) {
            for (UInt32 i = 0; i < 6; ++i)
                targetMac[i] = e.mac[i];
            targetMacValid = true;
        }
        IOLog("Ath10kHal: WMI READY status=%u mac=%02x:%02x:%02x:%02x:%02x:%02x valid=%s\n",
              e.readyStatus, e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5],
              e.macValid ? "yes" : "no");
    }

    if (e.informational) {
        IOLog("Ath10kHal: WMI skipping event id=%u bytes=%u credits-returned=%s\n",
              e.id, e.bytes, e.creditsReturned ? "yes" : "no");
    }
    if (e.creditsReturned) {
        IOLog("Ath10kHal: WMI credits total=%u available=%u outstanding=%u\n",
              wmiCredits.total, wmiCredits.available, wmiCredits.outstanding);
    }
}

bool Ath10kHal::
runWMIBootstrap()
{
    setupCompleteSent = false;
    wmiStatus = "not-run";
    wmiEventStatus = "not-run";
    wmiServiceAvailable = false;
    wmiServiceReady = false;
    targetMacValid = false;
    wmiReadyEventReceived = false;
    wmiReadyStatus = 0xffffffffu;
    wmiRxArmed = false;
    runtimeRxArmed = false;
    firmwareCrash = false;
    fwIndicator = 0xffffffffu;
    fwIndicatorBaseline = 0xffffffffu;
    wmiTxFail = "none";

    if (!htcServicesOk || wmiEndpoint == 0xff || !cePipesProgrammed) {
        wmiStatus = "prerequisite-mismatch";
        IOLog("Ath10kHal: WMI bootstrap BLOCKED services=%d endpoint=%u ce=%d\n",
              (int)htcServicesOk, wmiEndpoint, (int)cePipesProgrammed);
        return false;
    }

    // 信用账本必须在任何 WMI 事件到达前建立，否则 trailer 里的归还无处入账
    if (!wmiInitCredits()) {
        wmiStatus = "wmi-credits-invalid";
        IOLog("Ath10kHal: WMI credits INVALID credits=%u size=%u endpoint=%u\n",
              htcReady.credits, htcReady.creditSize, wmiEndpoint);
        return false;
    }

    if (!armWmiRx()) {
        wmiStatus = "wmi-rx-arm-failed";
        return false;
    }

    // SETUP_COMPLETE：无响应，作用是让固件开始发 WMI 事件
    UInt8 frame[Ath10k::kHTCControlMaxBytes]{};
    const UInt32 bytes = Ath10k::buildHTCSetupCompleteExFrame(frame, sizeof(frame),
                                                              htcReady.maxBundleMessages);
    if (!bytes) {
        wmiStatus = "setup-complete-build-failed";
        return false;
    }
    if (!htcSendControlFrame(frame, bytes)) {
        wmiStatus = "setup-complete-send-failed";
        IOLog("Ath10kHal: SETUP_COMPLETE send FAILED\n");
        return false;
    }
    setupCompleteSent = true;
    IOLog("Ath10kHal: SETUP_COMPLETE sent (%u bytes); waiting for WMI events\n", bytes);

    // 固件先发 SERVICE_AVAILABLE(3)，紧接着发 SERVICE_READY(1)。
    // 中间也可能夹着诊断类事件，全部按结构校验后跳过。
    // 每收一包都要重新挂 CE2 描述符，否则下一包无处落地。
    UInt32 elapsedMs = 0;
    UInt32 eventCount = 0;
    while (elapsedMs < Ath10k::kWMIServiceReadyTimeoutMs) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            wmiStatus = wmiServiceAvailable ? "wmi-service-ready-event-missing"
                                            : ((wmiEventStatus && wmiEventStatus[0]) ? wmiEventStatus
                                                                                    : "wmi-event-failed");
            IOLog("Ath10kHal: WMI bootstrap pump FAILED status=%s event-status=%s elapsed=%u ms last-id=%u\n",
                  wmiStatus, wmiEventStatus ? wmiEventStatus : "?", elapsedMs, wmiEventId);
            return false;
        }
        if (wmiServiceReady)
            break;
        if (gotEvent) {
            if (++eventCount >= Ath10k::kWMIServiceReadyEventMax) {
                wmiStatus = "wmi-event-limit";
                break;
            }
        } else {
            IOSleep(Ath10k::kWMIEventPollMs);
            elapsedMs += Ath10k::kWMIEventPollMs;
        }
    }
    wmiWaitMs = elapsedMs;

    if (!wmiServiceReady) {
        wmiStatus = "unexpected-wmi-event";
        IOLog("Ath10kHal: WMI bootstrap never saw SERVICE_READY (last id=%u available=%d)\n",
              wmiEventId, (int)wmiServiceAvailable);
        return false;
    }

    wmiStatus = "service-ready";
    IOLog("Ath10kHal: WMI SERVICE_READY ok build=0x%08x abi=0x%08x chains=%u mem=%u bits=%u waited=%u ms\n",
          wmiFwBuild, wmiAbi[0], wmiRfChains, wmiMemoryRequests, wmiServiceBits, elapsedMs);
    return true;
}

// ---------------------------------------------------------------------------
// M1-b2：WMI INIT + host memory + vdev create
//
// 与 Linux ath10k 的 TLV 路径一致：
//   SERVICE_READY(1) 给出固件 ABI / RF 链数 / host memory 请求 →
//   CE3 发 WMI INIT(0x1) → CE2 等 READY(2)（带 target MAC）→
//   CE3 发 VDEV_CREATE(0x5001, STA)。
// WMI 命令不能走 CE0：CE0/CE1 是 HTC 控制端点 0 专用。
// ---------------------------------------------------------------------------
bool Ath10kHal::
wmiInitCredits()
{
    wmiCreditsReady = false;
    if (wmiEndpoint == 0 || wmiEndpoint == 0xff)
        return false;
    if (!wmiCredits.initialize(htcReady.credits, htcReady.creditSize, wmiEndpoint))
        return false;
    wmiCreditsReady = true;
    IOLog("Ath10kHal: WMI credits ready total=%u size=%u endpoint=%u\n",
          wmiCredits.total, wmiCredits.size, wmiCredits.endpoint);
    return true;
}

bool Ath10kHal::
wmiSubmitCommand(UInt32 bytes, UInt32 &waitedMs)
{
    static constexpr UInt32 kTxCE = 3;   // WMI H2T

    waitedMs = 0;
    wmiTxFail = "none";

    if (wmiTxPoisoned) {
        wmiTxFail = "ce3-tx-poisoned";
        return false;
    }

    if (!cePipesProgrammed || !wmiCreditsReady || wmiEndpoint == 0xff ||
        bytes < Ath10k::kHTCHeaderBytes || bytes > Ath10k::kWMICommandBufferBytes ||
        !wmiTxBuffer.allocated() || !ceSrcRings[kTxCE].allocated()) {
        wmiTxFail = "prerequisite";
        return false;
    }

    // 上一条命令若已提交但完成状态未知，CE3 视为污染：禁止再发。
    // 注意：这个判断必须在清 wmiTxConsumed 之前，否则第二次提交会被自己拦住
    // （M1-b2 首轮真机就踩在这里：vdev 命令根本没发出去）。
    if (wmiTxOwned && !wmiTxConsumed) {
        // 上一条命令可能已被设备消费，只是发送完成等待超时/credit
        // 未回。先读 CE3 消费指针；已追上 next 就解除污染，否则
        // 继续阻塞（真机会因此连扫描都被 uncertain-previous 卡死）。
        const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
        Ath10k::CESnapshot snap{};
        if (Ath10k::readCESnapshot(regs, kTxCE, snap) &&
            (snap.currentSrcRead & (entries - 1u)) == (wmiTxNext & (entries - 1u))) {
            wmiTxConsumed = true;
            wmiTxOwned = false;
            ++ce3StaleRecoveries;
            wmiTxFail = "recovered-consumed";
            IOLog("Ath10kHal: WMI TX recovered stale submit slot=%u next=%u\n",
                  wmiTxSlot, wmiTxNext);
        } else {
            wmiTxFail = "uncertain-previous";
            IOLog("Ath10kHal: WMI TX BLOCKED uncertain previous submit (slot=%u next=%u)\n",
                  wmiTxSlot, wmiTxNext);
            return false;
        }
    }

    const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kTxCE, snap)) {
        wmiTxFail = "ce3-snapshot";
        IOLog("Ath10kHal: WMI TX ERROR CE3 snapshot read failed\n");
        return false;
    }
    // 寄存器里的索引是**自由计数**（Linux 侧同样按 nentries 取模），
    // 而且固件在 WMI INIT / vdev 之后会自己改写 currentSrcRead。
    // M1-c3 真机就是卡在这里：扫描从 bring-up 内联改成 45 s 后异步执行，
    // CE3 的读索引早已不是我们上次写下的值 → 预检判"not idle"→ 提交失败。
    // 0xDEADBEEF / 0xFFFFFFFF = SOC 没上电时的哨兵值，不是真索引
    if (snap.srcWriteIndex == 0xdeadbeefu || snap.currentSrcRead == 0xdeadbeefu ||
        snap.ctrl1 == 0xdeadbeefu || snap.srcWriteIndex == 0xffffffffu) {
        wmiTxFail = "ce3-asleep";
        IOLog("Ath10kHal: WMI TX ERROR CE3 registers read as sentinel "
              "(w=0x%08x r=0x%08x ctrl1=0x%08x) -> target asleep\n",
              snap.srcWriteIndex, snap.currentSrcRead, snap.ctrl1);
        return false;
    }

    const UInt32 mask     = entries - 1u;
    const UInt32 writeIdx = snap.srcWriteIndex & mask;
    const UInt32 readIdx  = snap.currentSrcRead & mask;
    wmiTxSrcWrite    = snap.srcWriteIndex;
    wmiTxSrcRead     = snap.currentSrcRead;
    wmiTxSrcWriteRaw = snap.srcWriteIndex;
    wmiTxSrcReadRaw  = snap.currentSrcRead;

    // 结构校验只对"环基址/长度/字节序"这些会导致数据错乱的项硬失败；
    // dmax（突发长度）是性能参数，固件在 WMI INIT 之后可能自己改，只记录不拦。
    const auto &ce3cfg = Ath10k::kCEHostConfig[kTxCE];
    if (snap.srcBase != ceSrcRings[kTxCE].dmaAddress32() || snap.srcSize != entries) {
        wmiTxFail = "ce3-structure";
        IOLog("Ath10kHal: WMI TX ERROR CE3 ring mismatch base=0x%08x expect=0x%08x "
              "size=%u expect=%u\n",
              snap.srcBase, ceSrcRings[kTxCE].dmaAddress32(), snap.srcSize, entries);
        return false;
    }
    if ((snap.ctrl1 & Ath10k::kCECtrl1SrcByteSwapMask) != 0) {
        wmiTxFail = "ce3-byteswap";
        IOLog("Ath10kHal: WMI TX ERROR CE3 byte-swap enabled ctrl1=0x%08x\n", snap.ctrl1);
        return false;
    }
    if ((snap.ctrl1 & Ath10k::kCECtrl1DmaxMask) !=
        (ce3cfg.srcSizeMax & Ath10k::kCECtrl1DmaxMask)) {
        IOLog("Ath10kHal: CE3 dmax changed ctrl1=0x%08x (expected dmax=0x%08x), continue\n",
              snap.ctrl1, ce3cfg.srcSizeMax & Ath10k::kCECtrl1DmaxMask);
    }

    // 判定统一由 Ath10k::ceSyncDecision() 给出（自由计数 + 账本），
    // 该函数在 tests/ath10k-policy-selftest.cpp 里有覆盖。
    UInt32 slot = 0;
    switch (Ath10k::ceSyncDecision(snap.srcWriteIndex, snap.currentSrcRead, entries,
                                   wmiTxOwned && !wmiTxConsumed, slot)) {
    case Ath10k::CeSyncAction::Submit:
        break;
    case Ath10k::CeSyncAction::Resync:
        ++ce3Resyncs;
        wmiTxFail = "ce3-resync";
        IOLog("Ath10kHal: CE3 RESYNC raw w/r=%u/%u masked=%u/%u -> slot=%u (resync #%u)\n",
              snap.srcWriteIndex, snap.currentSrcRead, writeIdx, readIdx,
              slot, ce3Resyncs);
        break;
    default:
        wmiTxFail = "ce3-not-idle";
        IOLog("Ath10kHal: WMI TX ERROR CE3 busy raw w/r=%u/%u masked=%u/%u entries=%u\n",
              snap.srcWriteIndex, snap.currentSrcRead, writeIdx, readIdx, entries);
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    const UInt32 next = Ath10k::ceRingNext(slot, entries);
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(wmiTxBuffer.dmaAddress());
    desc->nbytes  = static_cast<UInt16>(bytes);
    // QCA6174/QCA9377 的 CE 源描述符把 HTC 端点编码在 flags 的 bit2 起
    desc->flags   = static_cast<UInt16>(wmiEndpoint << 2);
    OSSynchronizeIO();

    if (!wmiTxBuffer.syncForDevice() || !ceSrcRings[kTxCE].syncForDevice()) {
        // Descriptor contents were modified before synchronization. A failed DMA
        // sync does not prove the device cannot observe a staged descriptor; never
        // overwrite this CE3 slot again until target reset establishes a new boundary.
        wmiTxPoisoned = true;
        wmiTxFail = "tx-sync-poisoned";
        return false;
    }

    if (!wmiCredits.reserve(bytes)) {
        wmiLastCost = wmiCredits.cost(bytes);
        wmiLastFrameBytes = bytes;
        wmiLastAvailable = wmiCredits.available;
        wmiLastOutstanding = wmiCredits.outstanding;
        wmiTxFail = "no-credit";
        IOLog("Ath10kHal: WMI TX NO CREDIT bytes=%u cost=%u available=%u outstanding=%u\n",
              bytes, wmiCredits.cost(bytes), wmiCredits.available, wmiCredits.outstanding);
        return false;
    }

    wmiLastCost = wmiCredits.cost(bytes);
    wmiLastFrameBytes = bytes;
    wmiLastAvailable = wmiCredits.available;
    wmiLastOutstanding = wmiCredits.outstanding;
    wmiTxSlot = slot;
    wmiTxNext = next;
    // 从这一刻起本次提交接管 CE3：完成状态未确认前禁止再发
    wmiTxConsumed = false;
    wmiTxOwned = true;   // 门铃可能已生效，此后任何失败都不允许重试

    const UInt32 base = Ath10k::ceBaseAddress(kTxCE);
    UInt32 readback = 0xffffffffu;
    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, next) ||
        !regs.read32(base + Ath10k::kCESrcWriteIndex, readback) || readback != next) {
        // The doorbell may have reached the device even when the write/readback
        // reports failure. A later read-pointer match is not sufficient proof
        // that this exact submission was consumed; quarantine CE3 until reset.
        wmiTxPoisoned = true;
        wmiTxFail = "doorbell-poisoned";
        IOLog("Ath10kHal: WMI TX doorbell FAILED; CE3 poisoned readback=%u expected=%u\n",
              readback, next);
        return false;
    }
    wmiTxSrcWrite = next;   // 门铃已推进，读写指针应以本次 next 为基准
    IOLog("Ath10kHal: WMI TX submitted CE3 slot=%u next=%u bytes=%u flags=0x%04x credits=%u/%u\n",
          slot, next, bytes, (unsigned)(wmiEndpoint << 2),
          wmiCredits.available, wmiCredits.total);

    // 等 CE3 消费（只等发送完成，响应从 CE2 来）
    for (;;) {
        OSSynchronizeIO();
        UInt32 srcRead = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead)) {
            wmiTxFail = "src-read";
            return false;
        }
        wmiTxSrcRead = srcRead;
        if ((srcRead & (entries - 1u)) == next) {
            wmiTxConsumed = true;
            IOLog("Ath10kHal: WMI TX consumed waited=%u ms\n", waitedMs);
            return true;
        }
        if (waitedMs >= Ath10k::kWMIInitTimeoutMs) {
            wmiTxFail = "timeout";
            IOLog("Ath10kHal: WMI TX TIMEOUT waited=%u ms srcRead=%u expected=%u\n",
                  waitedMs, srcRead, next);
            return false;
        }
        IOSleep(Ath10k::kWMIEventPollMs);
        waitedMs += Ath10k::kWMIEventPollMs;
    }
}

bool Ath10kHal::
runWMIInit()
{
    wmiInitOk = false;
    wmiInitStatus = "not-run";
    wmiInitTxBytes = 0;
    wmiInitWaitMs = 0;
    wmiHostMemoryCount = 0;
    wmiHostMemoryBytes = 0;

    if (!wmiServiceReady || !wmiCreditsReady || !cePipesProgrammed) {
        wmiInitStatus = "wmi-init-prerequisite";
        IOLog("Ath10kHal: WMI INIT BLOCKED service-ready=%d credits=%d ce=%d\n",
              (int)wmiServiceReady, (int)wmiCreditsReady, (int)cePipesProgrammed);
        return false;
    }
    if (!wmiBoot.serviceReady) {
        wmiInitStatus = "wmi-service-ready-snapshot-missing";
        return false;
    }
    if (!Ath10k::wmiABICompatible(wmiBoot.abi)) {
        wmiInitStatus = "wmi-init-abi-mismatch";
        IOLog("Ath10kHal: WMI INIT ABI MISMATCH fw=%08x %08x %08x %08x %08x %08x\n",
              wmiBoot.abi[0], wmiBoot.abi[1], wmiBoot.abi[2],
              wmiBoot.abi[3], wmiBoot.abi[4], wmiBoot.abi[5]);
        return false;
    }
    if (wmiMaxMessageSize &&
        wmiMaxMessageSize < Ath10k::kWMIInitFrameBytes - Ath10k::kHTCHeaderBytes) {
        wmiInitStatus = "wmi-init-message-too-small";
        IOLog("Ath10kHal: WMI INIT frame too large for endpoint max=%u need=%u\n",
              wmiMaxMessageSize, Ath10k::kWMIInitFrameBytes - Ath10k::kHTCHeaderBytes);
        return false;
    }

    // ---- 1) host memory：按 SERVICE_READY 的请求逐块分配 ----
    Ath10k::WMIHostMemoryChunk chunks[Ath10k::kWMIHostMemoryMax]{};
    const UInt32 count = wmiBoot.hostMemoryCount;
    if (count > Ath10k::kWMIHostMemoryMax ||
        count != wmiBoot.memoryRequests) {
        wmiInitStatus = "wmi-host-memory-count";
        return false;
    }
    for (UInt32 i = 0; i < count; ++i) {
        const Ath10k::WMIHostMemoryRequest &request = wmiBoot.hostMemory[i];
        const UInt32 bytes = Ath10k::hostMemoryRequestBytes(request);
        if (!bytes) {
            wmiInitStatus = "wmi-host-memory-size";
            IOLog("Ath10kHal: WMI host memory request %u invalid unit=%u flags=%u units=%u\n",
                  i, request.unitBytes, request.flags, request.units);
            return false;
        }
        Ath10kDMABuffer &buffer = wmiHostMemory[i];
        if (buffer.allocated() && buffer.length() != bytes) {
            wmiInitStatus = "wmi-host-memory-mismatch";
            return false;
        }
        if (!buffer.allocated() && !buffer.allocate(bytes, 128, nullptr)) {
            wmiInitStatus = buffer.allocationFailure();
            IOLog("Ath10kHal: WMI host memory %u alloc %u bytes FAILED reason=%s\n",
                  i, bytes, buffer.allocationFailure());
            return false;
        }
        bzero(buffer.virtualAddress(), static_cast<size_t>(bytes));
        if (!buffer.syncForDevice()) {
            wmiInitStatus = "wmi-host-memory-sync";
            return false;
        }
        chunks[i].id      = request.id;
        chunks[i].address = static_cast<UInt32>(buffer.dmaAddress());
        chunks[i].bytes   = bytes;
        wmiHostMemoryBytes += bytes;
    }
    wmiHostMemoryCount = count;

    if (wmiHostMemoryBytes > Ath10k::kWMIHostMemoryTotal) {
        wmiInitStatus = "wmi-host-memory-total";
        return false;
    }

    // ---- 2) 构造 INIT ----
    if (!wmiTxBuffer.allocated() &&
        !wmiTxBuffer.allocate(Ath10k::kWMICommandBufferBytes,
                              Ath10k::kCEDescriptorRingAlign, nullptr)) {
        wmiInitStatus = wmiTxBuffer.allocationFailure();
        IOLog("Ath10kHal: WMI TX buffer alloc FAILED reason=%s\n",
              wmiTxBuffer.allocationFailure());
        return false;
    }

    UInt8 *frame = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    const char *error = Ath10k::buildWMIInit(
        frame, Ath10k::kWMICommandBufferBytes, wmiBoot, wmiEndpoint,
        1 /* QCA9377 单 RF 链 */, chunks, count, wmiSeq);
    if (error) {
        wmiInitStatus = error;
        IOLog("Ath10kHal: WMI INIT build FAILED reason=%s chunks=%u chains=%u\n",
              error, count, wmiRfChains);
        return false;
    }
    wmiInitTxBytes = Ath10k::kWMIInitFrameBytes + 20 * count;
    if (wmiMaxMessageSize &&
        wmiInitTxBytes - Ath10k::kHTCHeaderBytes > wmiMaxMessageSize) {
        wmiInitStatus = "wmi-init-message-too-small";
        IOLog("Ath10kHal: WMI INIT frame %u exceeds endpoint max=%u chunks=%u\n",
              wmiInitTxBytes - Ath10k::kHTCHeaderBytes, wmiMaxMessageSize, count);
        return false;
    }
    if (wmiCredits.cost(wmiInitTxBytes) > wmiCredits.available) {
        wmiInitStatus = "wmi-init-no-credit";
        IOLog("Ath10kHal: WMI INIT no credit cost=%u available=%u total=%u\n",
              wmiCredits.cost(wmiInitTxBytes), wmiCredits.available, wmiCredits.total);
        return false;
    }

    if (!wmiEnsureRxArmed()) {
        wmiInitStatus = "wmi-rx-arm-failed";
        return false;
    }

    // ---- 3) 提交 INIT 并等 READY(2) ----
    UInt32 waited = 0;
    if (!wmiSubmitCommand(wmiInitTxBytes, waited)) {
        wmiInitStatus = (wmiTxFail && wmiTxFail[0]) ? wmiTxFail : "wmi-init-submit-failed";
        IOLog("Ath10kHal: WMI INIT submit FAILED reason=%s consumed=%d\n",
              wmiInitStatus, (int)wmiTxConsumed);
        return false;
    }
    ++wmiSeq;
    wmiInitWaitMs = waited;

    UInt32 elapsed = 0;
    while (elapsed < Ath10k::kWMIInitTimeoutMs) {
        if (wmiReadyEventReceived &&
            (wmiCredits.outstanding == 0 || elapsed >= Ath10k::kWMIInitCreditWaitMs))
            break;
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            // READY 已到但之后出错（例如信用帧异常）时不把 INIT 判死
            if (!wmiReadyEventReceived) {
                wmiInitStatus = wmiEventStatus;
                IOLog("Ath10kHal: WMI INIT pump FAILED status=%s elapsed=%u ms\n",
                      wmiEventStatus ? wmiEventStatus : "?", elapsed);
                return false;
            }
            break;
        }
        if (wmiReadyEventReceived && wmiReadyStatus != 0) {
            wmiInitStatus = "wmi-ready-firmware-rejected";
            return false;
        }
        if (!gotEvent) {
            IOSleep(Ath10k::kWMIEventPollMs);
            ++elapsed;
        }
    }

    if (!wmiReadyEventReceived) {
        wmiInitStatus = elapsed >= Ath10k::kWMIInitTimeoutMs ? "wmi-ready-timeout"
                                                            : "wmi-ready-missing";
        IOLog("Ath10kHal: WMI INIT never saw READY waited=%u ms last-id=%u\n",
              elapsed, wmiEventId);
        return false;
    }
    if (wmiReadyStatus != 0) {
        wmiInitStatus = "wmi-ready-firmware-rejected";
        return false;
    }

    wmiInitOk = true;
    wmiInitWaitMs = elapsed;
    wmiInitStatus = (wmiCredits.outstanding == 0) ? "ready" : "ready-credit-pending";
    applyTargetMac();

    IOLog("Ath10kHal: WMI INIT PASS status=0 chunks=%u mem=%u bytes=%u mac=%02x:%02x:%02x:%02x:%02x:%02x valid=%s waited=%u ms\n",
          wmiHostMemoryCount, wmiHostMemoryBytes, wmiInitTxBytes,
          targetMac[0], targetMac[1], targetMac[2], targetMac[3], targetMac[4], targetMac[5],
          targetMacValid ? "yes" : "no", wmiInitWaitMs);
    return true;
}

void Ath10kHal::
applyTargetMac()
{
    if (!targetMacValid)
        return;

    IEEE80211_ADDR_COPY(ic.ic_myaddr, targetMac);

    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    // 兼容层：更新 arpcom 里的以太网地址
    if_setlladdr(ifp, targetMac);

    // 接口已经发布时，把 BSD 侧 lladdr 也同步过去（等价于控制器
    // setHardwareAddress 里做的事），否则 ifconfig 仍会显示占位 MAC。
    if (attached && ifp->iface) {
        ifnet_t bsd = ifp->iface->getIfnet();
        if (bsd) {
            const errno_t error = ifnet_set_lladdr(bsd, targetMac, IEEE80211_ADDR_LEN);
            ifp->iface->setProperty(kIOMACAddress, targetMac, IEEE80211_ADDR_LEN);
            IOLog("Ath10kHal: ifnet_set_lladdr %s (err=%d)\n",
                  error == 0 ? "ok" : "failed", (int)error);
        }
    }

    IOLog("Ath10kHal: net80211 MAC set to %02x:%02x:%02x:%02x:%02x:%02x\n",
          targetMac[0], targetMac[1], targetMac[2], targetMac[3], targetMac[4], targetMac[5]);
}

bool Ath10kHal::
runWMIVdevCreate()
{
    wmiVdevOk = false;
    wmiVdevTxConsumed = false;
    wmiVdevStatus = "not-run";
    wmiVdevTxBytes = 0;
    wmiVdevWaitMs = 0;

    if (!wmiInitOk || !wmiTxBuffer.allocated()) {
        wmiVdevStatus = "vdev-create-prerequisite";
        IOLog("Ath10kHal: VDEV CREATE BLOCKED init=%d tx-buffer=%d\n",
              (int)wmiInitOk, (int)wmiTxBuffer.allocated());
        return false;
    }

    // 优先用固件上报的 MAC；无效时退回本地管理地址（避免组播地址）
    UInt8 mac[6]{};
    if (targetMacValid) {
        for (UInt32 i = 0; i < 6; ++i)
            mac[i] = targetMac[i];
    } else {
        for (UInt32 i = 0; i < 6; ++i)
            mac[i] = placeholderMac[i];
    }

    UInt8 *frame = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    const char *error = Ath10k::buildWMIVdevCreate(
        frame, Ath10k::kWMICommandBufferBytes, wmiEndpoint, mac, wmiSeq);
    if (error) {
        wmiVdevStatus = error;
        IOLog("Ath10kHal: VDEV CREATE build FAILED reason=%s mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
              error, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return false;
    }
    wmiVdevTxBytes = Ath10k::kWMIVdevCreateFrameBytes;
    if (wmiCredits.cost(wmiVdevTxBytes) > wmiCredits.available) {
        wmiVdevStatus = "vdev-no-credit";
        IOLog("Ath10kHal: VDEV CREATE no credit cost=%u available=%u total=%u\n",
              wmiCredits.cost(wmiVdevTxBytes), wmiCredits.available, wmiCredits.total);
        return false;
    }

    if (!wmiEnsureRxArmed()) {
        wmiVdevStatus = "vdev-rx-arm-failed";
        return false;
    }

    UInt32 waited = 0;
    if (!wmiSubmitCommand(wmiVdevTxBytes, waited)) {
        wmiVdevStatus = (wmiTxFail && wmiTxFail[0]) ? wmiTxFail : "vdev-submit-failed";
        IOLog("Ath10kHal: VDEV CREATE submit FAILED reason=%s consumed=%d ce3-w/r=%u/%u\n",
              wmiVdevStatus, (int)wmiTxConsumed, wmiTxSrcWrite, wmiTxSrcRead);
        return false;
    }
    ++wmiSeq;
    wmiVdevTxConsumed = true;
    wmiVdevWaitMs = waited;

    // vdev create 在本固件上没有语义响应，只有传输完成；
    // 顺手把可能到达的事件收掉以归还信用，超时不算失败。
    UInt32 elapsed = 0;
    while (elapsed < Ath10k::kWMIVdevTimeoutMs && wmiCredits.outstanding != 0) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent))
            break;
        if (!gotEvent) {
            IOSleep(Ath10k::kWMIEventPollMs);
            ++elapsed;
        }
    }
    wmiVdevWaitMs += elapsed;

    wmiVdevOk = true;
    wmiVdevStatus = (wmiCredits.outstanding == 0) ? "transport-complete"
                                                  : "transport-complete-credit-pending";
    IOLog("Ath10kHal: VDEV CREATE PASS id=0 type=STA mac=%02x:%02x:%02x:%02x:%02x:%02x seq=%u waited=%u ms credits=%u/%u\n",
          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
          static_cast<UInt32>(wmiSeq - 1), wmiVdevWaitMs,
          wmiCredits.available, wmiCredits.total);
    return true;
}

// ---------------------------------------------------------------------------
// M1-c2：HTT RX 环
//
// 真机（23:11）确认：扫描能发现 23 个 BSS 的事件，但固件不交任何帧
// （scan-mgmt=0、ce1-frames=0）。原因是主机从未投递 HTT RX 环。
// 这里按参考实现在同一颗芯片上验证过的顺序移植：
//   VERSION_REQ(12B) → RX_RING_CFG(48B) → AGGR_CFG(11B)
// 内存：index ring(4B 写索引) + ring(2048×LE32，指向 pool) + pool(1023×2048B)。
// ---------------------------------------------------------------------------
bool Ath10kHal::
httSubmitCommand(UInt32 bytes, UInt32 timeoutMs)
{
    static constexpr UInt32 kTxCE = 4;   // HTT H2T

    httTxConsumed = false;
    const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    if (!cePipesProgrammed || !httEndpoint || httEndpoint == 0xff ||
        !httTxBuffer.allocated() || !ceSrcRings[kTxCE].allocated() ||
        bytes < Ath10k::kHTCHeaderBytes || bytes > 64) {
        httSetupStatus = "htt-tx-prerequisite";
        return false;
    }

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kTxCE, snap) ||
        !validateBMIPipeStructure(kTxCE, snap) ||
        snap.srcWriteIndex >= entries || snap.currentSrcRead >= entries ||
        snap.srcWriteIndex != snap.currentSrcRead) {
        httSetupStatus = "htt-ce4-not-idle";
        IOLog("Ath10kHal: HTT TX CE4 not idle w/r=%u/%u\n",
              snap.srcWriteIndex, snap.currentSrcRead);
        return false;
    }

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    const UInt32 slot = snap.srcWriteIndex;
    const UInt32 next = Ath10k::ceRingNext(slot, entries);
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(httTxBuffer.dmaAddress());
    desc->nbytes  = static_cast<UInt16>(bytes);
    desc->flags   = static_cast<UInt16>(httEndpoint << 2);
    OSSynchronizeIO();

    if (!httTxBuffer.syncForDevice() || !ceSrcRings[kTxCE].syncForDevice()) {
        httSetupStatus = "htt-tx-sync";
        return false;
    }

    httTxSlot = slot;
    httTxNext = next;
    const UInt32 base = Ath10k::ceBaseAddress(kTxCE);
    UInt32 back = 0xffffffffu;
    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, next) ||
        !regs.read32(base + Ath10k::kCESrcWriteIndex, back) || back != next) {
        httSetupStatus = "htt-doorbell";
        IOLog("Ath10kHal: HTT TX doorbell FAILED readback=%u expected=%u\n", back, next);
        return false;
    }
    const auto *frameBytes = reinterpret_cast<const UInt8 *>(httTxBuffer.virtualAddress());
    IOLog("Ath10kHal: HTT TX submitted CE4 slot=%u next=%u bytes=%u type=%u\n",
          slot, next, bytes, bytes > 8 ? frameBytes[8] : 0xffu);

    UInt32 elapsed = 0;
    while (elapsed < timeoutMs) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            httSetupStatus = wmiEventStatus;
            return false;
        }
        UInt32 srcRead = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead)) {
            httSetupStatus = "htt-src-read";
            return false;
        }
        if ((srcRead & (entries - 1u)) == next) {
            httTxConsumed = true;
            return true;
        }
        IOSleep(Ath10k::kWMIEventPollMs);
        ++elapsed;
    }
    httSetupStatus = "htt-tx-timeout";
    IOLog("Ath10kHal: HTT TX TIMEOUT waited=%u ms\n", elapsed);
    return false;
}

bool Ath10kHal::
httWaitVersionReply(UInt32 timeoutMs)
{
    UInt32 elapsed = 0;
    while (elapsed < timeoutMs && !httVersionReceived) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent))
            return false;
        if (!gotEvent) {
            IOSleep(Ath10k::kWMIEventPollMs);
            ++elapsed;
        }
    }
    return httVersionReceived;
}

// M1d67：WMI ECHO 屏障。
//
// 参考实现 Ath10kRxSetup.hpp 在开始 HTT 之前先发 0x1d001（cookie 0xa7100044）
// 并等回复：确认 VDEV_CREATE 等前置 WMI 命令已被固件处理。
// 真机 M1d66：没有这一步时 `htt-version-received = 0`，固件不理 HTT 请求，
// RX 环无效 → 关联响应（走 HTT RX）永远收不到。
bool Ath10kHal::
runWMIEchoBarrier()
{
    echoBarrierOk = false;
    if (!wmiTxBuffer.allocated() || !wmiEndpoint || wmiEndpoint == 0xff)
        return false;
    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());

    // M1d74：撤回 M1d73 的 stage 1（0x5002）。
    //
    // 真机 M1d73：加上这条命令后，CE3 读索引不再推进 →
    // `wmiTxConsumed` 恒为 false → 下一条 WMI 被 `uncertain-previous` 拦下
    // （echo 因此超时），随后固件断言（firmware-crash=1）。
    // WMI command IDs and event IDs use separate namespaces. In the command
    // namespace, 0x5002 is VDEV_DELETE (not VDEV_STOP, whose ID is 0x5006);
    // in the event namespace, 0x5002 is VDEV_STOPPED. The experimental stage-1
    // builder emitted VDEV_DELETE immediately after VDEV_CREATE, which is why
    // that experiment remains disabled here.
    //
    // Any future stage-1 experiment must first establish the firmware state
    // transition and validate it independently before changing CE3 order.

    // M1d77：echo 的 HTC 序列号按参考实现显式指定。
    //
    // 参考实现 Ath10kRxSetup.hpp:59：f[5] = stage+2（stage 2 → 4）；
    // Ath10kWMI.hpp:271 的另一个 echo 写死 f[5]=1（注释 "INIT used sequence 0"）。
    // 总之都是**显式**值，不是自由计数器。
    //
    // 真机 M1d76 的判据：echo-reply-timeout —— CE3 已消费、信用已归还，
    // 只剩"固件不答复"，说明问题在命令内容/序列号而不在传输层。
    // M1d78：按参考实现显式指定为 4。
    //
    // 参考实现 Ath10kRxSetup.hpp:59：f[5] = stage+2，echo 属于 stage 2 → **4**。
    // 真机 M1d77 实测我们用自由计数器得到的是 **2**（那是参考里 VDEV_CREATE 的号），
    // 与参考差 2。既然 M1d76 已证明传输层正常（CE3 消费、信用归还），
    // 而固件仍不答复，序列号就是剩余可疑点里唯一有参考依据的一项。
    //
    // M1d79：上面这条推理已被证伪。真机 M1d78（seq=4）仍是 echo-reply-timeout，
    // 说明固件**一直都有回复**，只是回复在提交/回收窗口里被消费后丢掉了
    // （见本函数下方 M1d79 的记账修正与 docs/20 §18.4）。
    static constexpr UInt8 kWmiEchoSeqPerReference = 4;
    wmiEchoSeq = kWmiEchoSeqPerReference;

    // M1d79：提交前清"本次是否见过回复"，之后由 wmiPumpOnce 常驻记账。
    wmiEchoReplySeen = false;

    if (!Ath10k::buildWMIEcho(buf, Ath10k::kWMICommandBufferBytes, wmiEndpoint,
                              wmiEchoSeq, Ath10k::kWmiEchoCookie)) {
        wmiEchoStatus = "echo-build";
        return false;
    }
    // 先记账、再判提交结果：回复可能在 wmiSubmitAndReclaim 的回收循环里
    // 就已经被解析（它与信用回报同帧），此时提交是否"成功返回"都不影响回复已到的事实。
    const bool echoSubmitted = wmiSubmitAndReclaim(Ath10k::kWmiEchoBytes, 800);
    if (wmiEchoReplySeen) {
        ++wmiEchoReplyEarly;
        echoBarrierOk = true;
        wmiEchoStatus = "echo-ok";
        IOLog("Ath10kHal: WMI ECHO ok（回复在提交/回收窗口内到达，屏障通过）\n");
        return true;
    }
    if (!echoSubmitted) {
        wmiEchoStatus = wmiTxFail ? wmiTxFail : "echo-submit";
        return false;
    }
    // 等回复。
    //
    // 参考实现 Ath10kPCIDevice.cpp:2045-2062 的三态判据：
    //   txConsumed     —— CE3 读索引推进到 txNext
    //   replyReceived  —— 收到 0x1d001 事件
    //   creditReturned —— credits.outstanding == 0
    // 完成条件三者同时成立；**超时上限 5000 ms**，且明确不重传
    // （"Never refund or retry after an uncertain doorbell"）。
    //
    // M1d79：判据改为读取常驻的 wmiEchoReplySeen（对齐参考的 replyReceived），
    // 不再要求"下一条事件就是 echo"。原来的写法漏掉了在回收窗口内到达的回复，
    // 于是 M1d76/M1d77/M1d78 三轮读到的 echo-reply-timeout 都是**假阴性**。
    for (UInt32 i = 0; i < 5000; ++i) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            wmiEchoStatus = wmiEventStatus ? wmiEventStatus : "echo-pump";
            return false;
        }
        if (wmiEchoReplySeen) {
            ++wmiEchoReplyLate;
            echoBarrierOk = true;
            wmiEchoStatus = "echo-ok";
            IOLog("Ath10kHal: WMI ECHO ok（等待循环第 %u ms 收到回复，屏障通过）\n", i);
            return true;
        }
        if (!gotEvent)
            IOSleep(1);
    }
    // 超时后区分三种情况，与参考实现的三个状态码对应，
    // 便于下一轮直接判断卡在哪一环。
    if (!wmiTxConsumed)
        wmiEchoStatus = "echo-tx-timeout";        // CE3 没被消费
    else if (wmiCredits.outstanding != 0)
        wmiEchoStatus = "echo-credit-timeout";    // 命令发了但信用没回
    else
        wmiEchoStatus = "echo-reply-timeout";     // 命令发出、信用已回，但无回包
    IOLog("Ath10kHal: WMI ECHO 超时 status=%s consumed=%d outstanding=%u\n",
          wmiEchoStatus, (int)wmiTxConsumed, wmiCredits.outstanding);
    return false;
}

// M1d91：参考实现 LinkStage::Barrier（Ath10kConnection.hpp:651 / Ath10kNetwork.cpp:796）
// 在 VDEV_UP 之后发送 0x1d001（cookie 0xa7100047）并等回复。
// 少了这一步，VDEV_UP 可能还没被固件完全应用，数据帧（EAPOL）不会交给主机。
bool Ath10kHal::
runConnectionBarrier()
{
    connectionBarrierOk = false;
    connectionBarrierStatus = "not-run";
    if (!joinConnectionBarrier) {
        connectionBarrierStatus = "disabled";
        return true;
    }
    if (!wmiTxBuffer.allocated() || !wmiEndpoint || wmiEndpoint == 0xff) {
        connectionBarrierStatus = "prerequisite";
        return false;
    }

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    const UInt32 before = connectionBarrierReplies;
    if (!Ath10k::buildWMIEcho(buf, Ath10k::kWMICommandBufferBytes, wmiEndpoint,
                              wmiSeq, Ath10k::kWmiConnBarrierCookie)) {
        connectionBarrierStatus = "build";
        return false;
    }
    const bool submitted = wmiSubmitAndReclaim(Ath10k::kWmiEchoBytes, 800);
    if (connectionBarrierReplies > before) {
        connectionBarrierOk = true;
        connectionBarrierStatus = "barrier-ok";
        IOLog("Ath10kHal: connection barrier ok（回收窗口内收到 0xa7100047 回复）\n");
        return true;
    }
    if (!submitted) {
        connectionBarrierStatus = wmiTxFail ? wmiTxFail : "barrier-submit";
        return false;
    }
    for (UInt32 i = 0; i < 1500; ++i) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            connectionBarrierStatus = wmiEventStatus ? wmiEventStatus : "barrier-pump";
            return false;
        }
        if (connectionBarrierReplies > before) {
            connectionBarrierOk = true;
            connectionBarrierStatus = "barrier-ok";
            IOLog("Ath10kHal: connection barrier ok（等待 %u ms）\n", i);
            return true;
        }
        if (!gotEvent)
            IOSleep(1);
    }
    connectionBarrierStatus = "barrier-timeout";
    IOLog("Ath10kHal: connection barrier TIMEOUT consumed=%d outstanding=%u\n",
          (int)wmiTxConsumed, wmiCredits.outstanding);
    return false;
}

bool Ath10kHal::
runHTTRxSetup()
{
    // RX_RING_CFG submission transfers the posted pool to firmware. There is no
    // proven DMA-quiesce handshake here, so never rebuild/re-publish this ring
    // from a second setup attempt while the previous firmware ownership may live.
    if (httSetupStage >= 2) {
        httSetupStatus = "htt-ringcfg-already-attempted";
        IOLog("Ath10kHal: HTT RX setup BLOCKED: RX_RING_CFG already attempted\n");
        return false;
    }

    httSetupOk = false;
    httSetupStage = 0;
    httSetupStatus = "not-run";
    httVersionReceived = false;
    httVersionMajor = httVersionMinor = 0;
    httMessages = 0;
    httLastType = 0xffu;
    httLastPrefixBytes = 0;
    bzero(httLastPrefix, sizeof(httLastPrefix));
    httRxRingPosted = 0;
    httSeq = 0;
    httTxSlot = httTxNext = 0xffffffffu;
    httTxConsumed = false;

    if (!wmiInitOk || !htcServicesOk || httEndpoint == 0xff || !cePipesProgrammed) {
        httSetupStatus = "prerequisite";
        IOLog("Ath10kHal: HTT RX setup BLOCKED init=%d services=%d endpoint=%u\n",
              (int)wmiInitOk, (int)htcServicesOk, httEndpoint);
        return false;
    }

    const UInt64 poolBytes = static_cast<UInt64>(Ath10k::kHTTRxPosted) *
                             Ath10k::kHTTRxBufferBytes;
    if (!httTxBuffer.allocated() &&
        !httTxBuffer.allocate(64, Ath10k::kCEDescriptorRingAlign, nullptr)) {
        httSetupStatus = "htt-tx-allocation";
        return false;
    }
    if (!httRxIndex.allocated() &&
        !httRxIndex.allocate(8, Ath10k::kCEDescriptorRingAlign, nullptr)) {
        httSetupStatus = "htt-index-allocation";
        return false;
    }
    if (!httRxRing.allocated() &&
        !httRxRing.allocate(Ath10k::kHTTRingEntries * 4,
                            Ath10k::kCEDescriptorRingAlign, nullptr)) {
        httSetupStatus = "htt-ring-allocation";
        return false;
    }
    if (!httRxPool.allocated() &&
        !httRxPool.allocate(poolBytes, 128, nullptr, Ath10kDMABuffer::Role::Payload)) {
        httSetupStatus = httRxPool.allocationFailure();
        IOLog("Ath10kHal: HTT RX pool %llu bytes alloc FAILED reason=%s\n",
              poolBytes, httRxPool.allocationFailure());
        return false;
    }
    if (!Ath10k::dmaSpan32(httRxPool.dmaAddress(), poolBytes) ||
        !Ath10k::dmaSpan32(httRxRing.dmaAddress(), httRxRing.length()) ||
        !Ath10k::dmaSpan32(httRxIndex.dmaAddress(), httRxIndex.length())) {
        httSetupStatus = "htt-rx-address";
        return false;
    }

    // 环与索引：ring[i] 指向 pool 里第 i 个 buffer；索引初值 = 已投递数
    auto *ring = static_cast<UInt8 *>(httRxRing.virtualAddress());
    auto *pool = static_cast<UInt8 *>(httRxPool.virtualAddress());
    bzero(ring, static_cast<size_t>(httRxRing.length()));
    bzero(pool, static_cast<size_t>(poolBytes));
    for (UInt32 i = 0; i < Ath10k::kHTTRxPosted; ++i)
        Ath10k::htcWriteLE32(ring + 4 * i,
                     static_cast<UInt32>(httRxPool.dmaAddress() +
                                         static_cast<UInt64>(i) * Ath10k::kHTTRxBufferBytes));
    Ath10k::htcWriteLE32(static_cast<UInt8 *>(httRxIndex.virtualAddress()), Ath10k::kHTTRxPosted);
    if (!httRxPool.syncForDevice() || !httRxRing.syncForDevice() ||
        !httRxIndex.syncForDevice()) {
        httSetupStatus = "htt-rx-sync";
        return false;
    }
    httRxRingPosted = Ath10k::kHTTRxPosted;

    // M1-d3：RX 环软件状态（槽位 → 缓冲 id 恒等映射，与 ring 初始化一致）
    if (!httRxIds) {
        httRxIds = IONew(UInt16, Ath10k::kHTTRingEntries);
        if (httRxIds)
            for (UInt32 i = 0; i < Ath10k::kHTTRingEntries; ++i)
                httRxIds[i] = static_cast<UInt16>(i % Ath10k::kHTTRxPosted);
    }
    // The firmware must never receive an RX ring unless the host can map each
    // returned slot to its pool buffer. Fail before VERSION/RX_RING_CFG traffic.
    if (!httRxIds) {
        httSetupStatus = "htt-rx-id-allocation";
        IOLog("Ath10kHal: HTT RX setup BLOCKED: RX slot ID table allocation failed\n");
        return false;
    }
    httRxReadIdx = 0;
    httRxWriteIdx = Ath10k::kHTTRxPosted;

    UInt8 *frame = static_cast<UInt8 *>(httTxBuffer.virtualAddress());

    // 1) VERSION_REQ
    UInt32 bytes = Ath10k::buildHTTVersionReq(frame, 64, httEndpoint, httSeq++);
    if (!bytes || !httSubmitCommand(bytes, 800)) {
        httSetupStatus = httSetupStatus ? httSetupStatus : "htt-version-submit";
        return false;
    }
    httSetupStage = 1;
    if (!httWaitVersionReply(700))
        IOLog("Ath10kHal: HTT version reply missing; continuing to RX ring cfg\n");
    else
        IOLog("Ath10kHal: HTT version %u.%u\n", httVersionMajor, httVersionMinor);

    // 2) RX_RING_CFG
    bytes = Ath10k::buildHTTRxRingCfg(frame, 64, httEndpoint, httSeq++,
                                      httRxIndex.dmaAddress(), httRxRing.dmaAddress());
    if (!bytes) {
        httSetupStatus = "htt-ringcfg-build";
        return false;
    }
    // Latch before submit: a failed return may still be ambiguous about whether
    // the command reached firmware. Do not retry by rewriting DMA-visible state.
    httSetupStage = 2;
    if (!httSubmitCommand(bytes, 1200)) {
        httSetupStatus = "htt-ringcfg-submit";
        return false;
    }
    // RX_RING_CFG was submitted: firmware may now own the posted pool.
    rxPaddrOrdered.clear();
    rxPaddrRefill.clear();
    httRxOwnership.resetFirmwarePosted();

    // 3) AGGR_CFG
    bytes = Ath10k::buildHTTAggrCfg(frame, 64, httEndpoint, httSeq++);
    if (!bytes || !httSubmitCommand(bytes, 1200)) {
        httSetupStatus = !bytes ? "htt-aggr-build" : "htt-aggr-submit";
        return false;
    }
    httSetupStage = 3;

    httSetupOk = true;
    httSetupStatus = "rx-ring-posted";
    IOLog("Ath10kHal: HTT RX READY posted=%u pool=%llu bytes version=%u.%u msgs=%u\n",
          httRxRingPosted, poolBytes, httVersionMajor, httVersionMinor, httMessages);
    return true;
}

// ---------------------------------------------------------------------------
// M1-c1：扫描命令通路（PDEV 参数 → SCAN_CHAN_LIST → START_SCAN → 收集结果）
//
// 先只把 WMI 层打通并发布到 ioreg（SSID 列表），net80211 的扫描结果对接
// 放到 M1-c2。扫描用被动模式（PASSIVE），首轮跳过 DFS 信道。
// ---------------------------------------------------------------------------
bool Ath10kHal::
wmiSubmitAndReclaim(UInt32 bytes, UInt32 reclaimTimeoutMs)
{
    if (wmiRxPoisoned || !wmiEnsureRxArmed()) {
        wmiTxFail = wmiRxPoisoned ? "ce2-rx-poisoned" : "rx-arm";
        return false;
    }

    UInt32 waited = 0;
    if (!wmiSubmitCommand(bytes, waited))
        return false;
    ++wmiSeq;

    // 走到这里命令**已经入环并敲过门**，后续只是等 credit 回来。
    // 因此回收阶段无论出什么问题都不能判"命令失败"——真机 M1d31/M1d32 就是
    // 因为 CE1 补缓冲失败而把已经发出的 VDEV_UP 误判成失败。
    UInt32 elapsed = 0;
    while (elapsed < reclaimTimeoutMs && wmiCredits.outstanding != 0) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            ++wmiReclaimPumpFails;
            wmiTxFail = wmiEventStatus ? wmiEventStatus : "wmi-pump-failed";
            IOLog("Ath10kHal: WMI reclaim pump FAILED reason=%s outstanding=%u（命令已提交，继续）\n",
                  wmiTxFail, wmiCredits.outstanding);
            break;
        }
        if (!gotEvent) {
            IOSleep(Ath10k::kWMIEventPollMs);
            ++elapsed;
        }
    }
    if (wmiCredits.outstanding != 0) {
        // 命令本身已提交，只是 credit 没回来：记录但不判失败，
        // 否则会误伤已经发出去的命令（真机 M1d31 就是这样丢了 VDEV_UP）。
        ++wmiReclaimTimeouts;
        IOLog("Ath10kHal: WMI credit reclaim timeout outstanding=%u (command已提交)\n",
              wmiCredits.outstanding);
    }
    return true;
}

bool Ath10kHal::
runWMIPdevSetup()
{
    pdevSetupOk = false;
    pdevSetupStatus = "not-run";

    if (!wmiInitOk || !wmiTxBuffer.allocated()) {
        pdevSetupStatus = "prerequisite";
        return false;
    }

    UInt8 *frame = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    for (UInt32 param = 1; param <= 2; ++param) {
        if (!Ath10k::buildWMIPdevSetParam(frame, Ath10k::kWMICommandBufferBytes,
                                          wmiEndpoint, param, 1, wmiSeq)) {
            pdevSetupStatus = "build-failed";
            return false;
        }
        if (!wmiSubmitAndReclaim(Ath10k::kWmiPdevSetParamFrameBytes, 2000)) {
            pdevSetupStatus = wmiTxFail;
            IOLog("Ath10kHal: PDEV_SET_PARAM param=%u FAILED reason=%s\n",
                  param, pdevSetupStatus ? pdevSetupStatus : "?");
            return false;
        }
        IOLog("Ath10kHal: PDEV_SET_PARAM param=%u value=1 ok credits=%u/%u\n",
              param, wmiCredits.available, wmiCredits.total);
    }

    pdevSetupOk = true;
    pdevSetupStatus = "chains-1x1";
    return true;
}

bool Ath10kHal::
runWMIScanSetup()
{
    scanSetupOk = false;
    scanStatus = "not-run";

    if (!pdevSetupOk || !wmiVdevOk || !wmiTxBuffer.allocated()) {
        scanStatus = "prerequisite";
        IOLog("Ath10kHal: SCAN setup BLOCKED pdev=%d vdev=%d buffer=%d\n",
              (int)pdevSetupOk, (int)wmiVdevOk, (int)wmiTxBuffer.allocated());
        return false;
    }

    UInt8 *frame = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    if (!Ath10k::buildWMIScanChanList(frame, Ath10k::kWMICommandBufferBytes,
                                      wmiEndpoint, wmiSeq)) {
        scanStatus = "build-failed";
        return false;
    }
    const UInt32 bytes = 24 + 28 * Ath10k::kWmiScanChannelCount;
    if (!wmiSubmitAndReclaim(bytes, 2000)) {
        scanStatus = wmiTxFail;
        IOLog("Ath10kHal: SCAN_CHAN_LIST FAILED reason=%s\n", scanStatus ? scanStatus : "?");
        return false;
    }

    scanSetupOk = true;
    scanStatus = "channel-list";
    IOLog("Ath10kHal: SCAN_CHAN_LIST ok channels=%u bytes=%u credits=%u/%u\n",
          Ath10k::kWmiScanChannelCount, bytes, wmiCredits.available, wmiCredits.total);
    return true;
}

bool Ath10kHal::
runWMIScan()
{
    scanOk = false;
    scanStarted = false;
    scanCompleted = false;
    scanEvents = 0;
    scanMgmtFrames = 0;
    scanBssCount = 0;
    scanReason = 0xffffffffu;
    scanLastFreq = 0;
    scanWaitMs = 0;
    scanEvStarted = scanEvCompleted = scanEvBssChan = 0;
    scanEvForeignChan = scanEvOther = 0;
    scanStatus = "not-run";

    if (!scanSetupOk) {
        scanStatus = "prerequisite";
        return false;
    }

    UInt8 *frame = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    // 定向扫描（WCL 带 SSID 的请求）覆盖 DFS 信道：5GHz 的 52~144 全是 DFS，
    // 跳过它们会让这些网络永远扫不到，macOS 直接报"未能加入网络"而不发关联。
    const bool directed = ic.ic_wcl_scan_ssid_length != 0 ||
                          ic.ic_des_esslen != 0;
    const bool includeDfs = directed;
    const UInt32 bytes = Ath10k::wmiStartScanFrameBytes(includeDfs);
    if (bytes > Ath10k::kWMICommandBufferBytes) {
        scanStatus = "frame-too-big";
        return false;
    }
    // 主动扫描：非 DFS 信道上发 probe request，比被动扫描更容易拿到帧；
    // 若固件确实不把扫描结果交给 WMI，这里仍会是 scan-mgmt=0。
    if (!Ath10k::buildWMIStartScan(frame, Ath10k::kWMICommandBufferBytes,
                                   wmiEndpoint, wmiSeq, false, true, includeDfs)) {
        scanStatus = "build-failed";
        return false;
    }
    scanDirected = (directed || ic.ic_wcl_scan_requested) ? 1u : 0u;
    scanChannelCountUsed = Ath10k::wmiStartScanChannelCount(includeDfs);
    if (!wmiEnsureRxArmed()) {
        scanStatus = "rx-arm-failed";
        return false;
    }

    UInt32 waited = 0;
    bool submitted = wmiSubmitCommand(bytes, waited);
    if (!submitted && ath10kStrEq(wmiTxFail, "ce3-asleep") &&
        ensureTargetAwake("scan-retry")) {
        // 只有"读到哨兵值"这一种失败可以重试：提交根本没发生，CE3 未被污染
        IOLog("Ath10kHal: START_SCAN retry after re-wake\n");
        submitted = wmiSubmitCommand(bytes, waited);
    }
    if (!submitted) {
        scanStatus = wmiTxFail;
        IOLog("Ath10kHal: START_SCAN submit FAILED reason=%s ce3-w/r=%u/%u\n",
              scanStatus ? scanStatus : "?", wmiTxSrcWrite, wmiTxSrcRead);
        return false;
    }
    ++wmiSeq;
    IOLog("Ath10kHal: WMI START_SCAN submitted bytes=%u channels=%u\n",
          bytes, Ath10k::wmiStartScanChannelCount());

    bool pumpFailed = false;
    UInt32 elapsed = 0;
    UInt32 drain = 0;
    while (elapsed < Ath10k::kWmiScanCollectMs) {
        // M1d105：连接准备已经请求中止扫描。立刻退出，不能继续与连接
        // worker 并发泵 CE2 或提交 WMI 命令。
        if (scanAbortRequested) {
            scanStatus = "aborted-for-join";
            IOLog("Ath10kHal: SCAN aborted for join waited=%u ms\n", elapsed);
            return false;
        }
        // detach 可能与本轮扫描并发：一旦开始拆除就立刻退出轮询，
        // 否则 DMA 缓冲被释放后我们还会继续读它。
        if (shuttingDown) {
            scanStatus = "aborted-detach";
            IOLog("Ath10kHal: SCAN aborted (detaching) waited=%u ms\n", elapsed);
            return false;
        }
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            pumpFailed = true;
            break;
        }
        // 实时喂帧：不要等整轮扫描结束才把 beacon 交给 net80211/WCL。
        // 菜单第二次打开时 WCL 已清空列表，若这里还在暂存，就会看到
        // 数秒空列表。每攒够 8 帧就喂一次，WCL 能边扫边刷新。
        if (scanStageCount > 0)
            feedStagedScanFrames();
        if (scanCompleted) {
            if (!gotEvent) {
                IOSleep(Ath10k::kWMIEventPollMs);
                ++drain;
            }
            if (drain >= Ath10k::kWmiScanDrainMs)
                break;
            continue;
        }
        if (!gotEvent) {
            IOSleep(Ath10k::kWMIEventPollMs);
            ++elapsed;
        }
    }
    scanWaitMs = elapsed;

    if (pumpFailed) {
        scanStatus = wmiEventStatus;
        IOLog("Ath10kHal: SCAN pump FAILED status=%s events=%u mgmt=%u\n",
              wmiEventStatus ? wmiEventStatus : "?", scanEvents, scanMgmtFrames);
        return false;
    }
    if (!scanCompleted) {
        scanStatus = "timeout";
        IOLog("Ath10kHal: SCAN TIMEOUT waited=%u ms events=%u mgmt=%u started=%d\n",
              elapsed, scanEvents, scanMgmtFrames, (int)scanStarted);
        return false;
    }

    scanOk = (scanReason == 0);
    scanStatus = scanOk ? "complete" : "complete-with-reason";
    IOLog("Ath10kHal: SCAN %s reason=%u events=%u mgmt=%u bss=%u waited=%u ms\n",
          scanOk ? "PASS" : "FAILED", scanReason, scanEvents, scanMgmtFrames,
          scanBssCount, elapsed);
    return scanOk;
}

// ic_tree 里是否已有本次连接请求的目标 AP（按 des_bssid / des_essid 匹配）
bool Ath10kHal::
hasJoinTarget()
{
    if (!(ic.ic_wcl_join_requested || ic.ic_des_esslen != 0))
        return false;
    const bool wantBssid = (ic.ic_flags & IEEE80211_F_DESBSSID) != 0;
    for (struct ieee80211_node *ni = RB_MIN(ieee80211_tree, &ic.ic_tree);
         ni != nullptr; ni = RB_NEXT(ieee80211_tree, &ic.ic_tree, ni)) {
        if (wantBssid) {
            if (IEEE80211_ADDR_EQ(ni->ni_bssid, ic.ic_des_bssid))
                return true;
            continue;
        }
        if (ic.ic_des_esslen != 0 && ni->ni_esslen == (u_int)ic.ic_des_esslen &&
            memcmp(ni->ni_essid, ic.ic_des_essid, ic.ic_des_esslen) == 0)
            return true;
    }
    return false;
}

// M1d58：从信标/探针响应里取 WMM 参数 IE（221 / OUI 00:50:f2 / type 2 / subtype 2）。
// 布局：id(1) len(1) | OUI(3) type(1) subtype(1) version(1) qosinfo(1) | 4×4 字节 AC 参数
// M1d59：取出指定 tag 的 IE 原始字节（含 id/len），最多 cap 字节。
static UInt32 ath10kCopyIe(const UInt8 *frame, UInt32 length, UInt8 tag,
                           UInt8 *out, UInt32 cap, UInt32 offset)
{
    if (!frame || length < offset + 2 || !out || cap < 2)
        return 0;
    UInt32 p = offset;
    while (p + 2 <= length) {
        const UInt32 len = frame[p + 1];
        if (p + 2 + len > length)
            break;
        if (frame[p] == tag) {
            UInt32 n = 2 + len;
            if (n > cap)
                n = cap;
            for (UInt32 i = 0; i < n; ++i)
                out[i] = frame[p + i];
            return n;
        }
        p += 2 + len;
    }
    return 0;
}

static bool ath10kParseWmmIe(const UInt8 *frame, UInt32 length, UInt8 out[16])
{
    if (!frame || length < 36)
        return false;
    UInt32 p = 36;                        // 24 头 + 12 固定字段
    while (p + 2 <= length) {
        const UInt8 id = frame[p];
        const UInt32 len = frame[p + 1];
        if (p + 2 + len > length)
            break;
        if (id == 221 && len >= 22) {     // WMM 参数集
            const UInt8 *pl = frame + p + 2;
            if (pl[0] == 0x00 && pl[1] == 0x50 && pl[2] == 0xf2 &&
                pl[3] == 2 && pl[4] == 2) {
                for (UInt32 i = 0; i < 16; ++i)
                    out[i] = pl[7 + i];
                return true;
            }
        }
        p += 2 + len;
    }
    return false;
}

void Ath10kHal::
applyScanInfo()
{
    const Ath10k::WMIScanInfo &info = scanInfo;

    if (info.scanEvent) {
        ++scanEvents;
        scanLastFreq = info.scanFreq;
        if (info.scanType == 1) {
            scanStarted = true;
            ++scanEvStarted;
        } else if (info.scanType == 2) {
            scanCompleted = true;
            scanReason = info.scanReason;
            ++scanEvCompleted;
        } else if (info.scanType == 4) {
            ++scanEvBssChan;      // 固件在信道上发现了 BSS
        } else if (info.scanType == 8) {
            ++scanEvForeignChan;
        } else {
            ++scanEvOther;
        }
        // 明细只在第 1 轮打印：每轮几十行 IOLog 会明显拖慢系统（r1 降噪）
        if (scanRounds <= 1) {
            IOLog("Ath10kHal: SCAN event type=%u reason=%u freq=%u\n",
                  info.scanType, info.scanReason, info.scanFreq);
        }
    }

    if (info.mgmtRx) {
        ++scanMgmtFrames;

        // M1d81：MGMT_RX 全量轨迹（不受 status/子类型过滤影响）。
        {
            const UInt8 st = (info.mgmtFrame && info.mgmtFrameLength >= 1)
                                 ? static_cast<UInt8>(info.mgmtFrame[0] & 0xf0) : 0xff;
            const UInt8 ch = info.mgmtChannel <= 255
                                 ? static_cast<UInt8>(info.mgmtChannel) : 0;
            mgmtRxTrace[mgmtRxTracePos & 7] = { st, ch, info.mgmtStatus };
            ++mgmtRxTracePos;
            mgmtRxLastStatus = info.mgmtStatus;
            if (info.mgmtStatus == 0) ++mgmtRxStatusZero;
            else ++mgmtRxStatusNonZero;
        }

        // M1d80：目标 BSS 取证（必须在下面的 early-return 之前做）。
        // ic_bss 就是连接时下发给固件的那个 BSS；它发来的帧能不能收到、
        // 是在哪个信道上收到的，直接决定"认证响应收不到"是信道问题还是发侧问题。
        if (ic.ic_bss && info.mgmtFrame && info.mgmtFrameLength >= 24 &&
            IEEE80211_ADDR_EQ(info.bssMac, ic.ic_bss->ni_bssid)) {
            ++joinTargetFrames;
            joinTargetLastChannel = info.mgmtChannel;
            joinTargetLastSnr = info.mgmtSnr;
            joinTargetLastSubtype = info.mgmtFrame[0] & 0xf0;
            if (ic.ic_state == IEEE80211_S_AUTH) {
                ++joinTargetFramesAuth;
                if (joinTargetLastSubtype == 0x80)
                    ++joinTargetBeaconsAuth;
            }
            if (joinTargetLastSubtype == 0xb0)
                ++joinTargetAuthResp;
        }

        // M1-c3：原始帧先暂存 —— 这是 ic_tree 建节点的唯一入口。
        // 必须在下面的 return 分支之前做，否则 SSID 相同/BSSID 非法的帧会被漏掉。
        if (info.mgmtFrame && info.mgmtFrameLength >= 24 && info.mgmtStatus == 0)
            stageScanFrame(info);
        if (!info.bssValid)
            return;
        // 同一 BSSID 只记一条，后到的更新 SNR/信道
        for (UInt32 i = 0; i < scanBssCount; ++i) {
            if (bcmp(scanBss[i].mac, info.bssMac, 6) != 0)
                continue;
            scanBss[i].channel = info.mgmtChannel;
            scanBss[i].snr = info.mgmtSnr;
            if (!scanBss[i].wmmValid && info.mgmtFrame &&
                ath10kParseWmmIe(info.mgmtFrame, info.mgmtFrameLength,
                                 scanBss[i].wmm))
                scanBss[i].wmmValid = true;
            if (!apHtCapsLen && info.mgmtFrame && info.bssValid) {
                apHtCapsLen = ath10kCopyIe(info.mgmtFrame, info.mgmtFrameLength, 45,
                                           apHtCaps, sizeof(apHtCaps), 36);
            }
            if (!scanBss[i].rsnLen && info.mgmtFrame)
                scanBss[i].rsnLen = ath10kCopyIe(info.mgmtFrame, info.mgmtFrameLength,
                                                 48, scanBss[i].rsn,
                                                 sizeof(scanBss[i].rsn), 36);
            if (info.bssSsidLen && !scanBss[i].ssidLen) {
                scanBss[i].ssidLen = info.bssSsidLen;
                for (UInt32 k = 0; k < info.bssSsidLen && k < 32; ++k)
                    scanBss[i].ssid[k] = info.bssSsid[k];
            }
            return;
        }
        if (scanBssCount >= 16)
            return;
        ScanBssEntry &entry = scanBss[scanBssCount];
        for (UInt32 i = 0; i < 6; ++i)
            entry.mac[i] = info.bssMac[i];
        entry.ssidLen = info.bssSsidLen <= 32 ? info.bssSsidLen : 32;
        for (UInt32 i = 0; i < entry.ssidLen; ++i)
            entry.ssid[i] = info.bssSsid[i];
        entry.channel = info.mgmtChannel;
        entry.snr = info.mgmtSnr;
        entry.wmmValid = false;
        entry.rsnLen = 0;
        if (info.mgmtFrame &&
            ath10kParseWmmIe(info.mgmtFrame, info.mgmtFrameLength, entry.wmm))
            entry.wmmValid = true;
        if (info.mgmtFrame)
            entry.rsnLen = ath10kCopyIe(info.mgmtFrame, info.mgmtFrameLength, 48,
                                        entry.rsn, sizeof(entry.rsn), 36);
        ++scanBssCount;
        if (scanRounds <= 1) {
            IOLog("Ath10kHal: SCAN BSS ssid=%u.%s mac=%02x:%02x:%02x:%02x:%02x:%02x chan=%u snr=%u\n",
                  entry.ssidLen, entry.ssid, entry.mac[0], entry.mac[1], entry.mac[2],
                  entry.mac[3], entry.mac[4], entry.mac[5], entry.channel, entry.snr);
        }
    }
}

// ---------------------------------------------------------------------------
// M1-c3：把扫描结果交给 net80211（ic_tree 节点 + WCL 事件）
//
// 数据流：
//   WMI MGMT_RX（beacon / probe response 原始帧）
//     → stageScanFrame()：扫描线程里只做定长拷贝（缓冲随时会被下一个 CE2 包覆盖）
//     → runScanCompletion()：切到 workloop，feedStagedScanFrames()
//     → mbuf + ieee80211_find_rxnode + ieee80211_input
//     → net80211 的 ieee80211_recv_probe_resp 自行建/更新 ic_tree 节点，
//       并在 AIRPORT_WCL 下发出 IEEE80211_EVT_BEACON
//     → AirportWCL::publishWCLBeacon → 系统 Wi-Fi 列表
//
// 必须走 workloop：WCL 的 BEACON 回调里会直接 postMessage / 查 rfcomm 状态，
// 那些都属于 RX 上下文（iwx 也是在 workloop 的 task 里调 ieee80211_inputm）。
//
// 采用 docs/09 的路径 A（喂原始帧）而不是手工填节点：rate/RSN/HT/capinfo
// 全部由协议栈按帧内容填好，后面做连接时可以直接复用同一批节点。
// ---------------------------------------------------------------------------

// M1-c3 r1 的扫描节流参数（tick = 1 s，由 scanTimer 驱动）
// 开机后无条件扫描的轮数。**故意为 0**：r0 卡死后，先让新版本在"完全不扫描"
// 的状态下证明驱动空闲时是稳定的，再由系统扫描请求（打开 Wi-Fi 菜单）触发扫描。
// 这样一次重启就能把"驱动加载/空闲"和"扫描/喂帧"两件事分开定性。见 docs/13。
static constexpr UInt32 kScanInitialRounds    = 0;
static constexpr UInt32 kScanGapTicks         = 2;   // 成功一轮后到下一轮的最小间隔（原 10s 导致菜单刷新等待）
static constexpr UInt32 kScanMaxRoundsPerReq  = 2;   // 同一个系统扫描请求最多触发几轮
static constexpr UInt32 kScanBackoffBaseTicks = 5;   // 失败退避起点
static constexpr UInt32 kScanBackoffMaxTicks  = 35;  // 失败退避上限
static constexpr UInt32 kScanRoundHangTicks   = 40;  // 单轮超过这么多秒视为卡死
// 开机静默期：这段时间内不响应任何扫描请求，给"驱动加载+空闲"留出可观察窗口。
// 目的是把"r0 卡死"定性成驱动装载问题还是扫描/喂帧问题（见 docs/13）。
static constexpr UInt32 kScanGraceTicks       = 60;

// 构建标记：真机验证时先看 ath10k-build，避免"到底跑的是哪一版"的扯皮
// 同一次"点击"最多尝试几次连接；两次尝试之间至少间隔多少 tick（1 tick ≈ 1 秒）
static constexpr UInt32 kJoinMaxAttemptsPerRequest = 3;
static constexpr UInt32 kJoinRetryCooldownTicks = 1;

static constexpr const char *kAth10kBuildTag = "M1d135";

// M1d65：联调自测连接的目标（等价于用户在 UI 里点选）。发布前置 false。
// M1d75：链路已验证到"发出 EAPOL msg2"，剩下的四步握手需要真实 PSK。
// 自测连接用的是占位 PSK，必然导致 AP 校验 MIC 失败并 deauth；
// 而且它会提前占用 ic_des_essid / ic_wcl_join_requested，干扰 WCL 的正常流程。
// 因此关闭，改由 UI 点选（密码由系统经 WCL 下发给 net80211）。
// M1d82（**测试版**）：临时打开联调自测连接，让驱动在开机后自己尝试连 2F，
// 不依赖 airportd/WCL 的状态机。PSK 仍是占位值，四步握手必然失败，
// 本版只用来看"关联请求发出后 AP 有没有回关联响应"。
// 验证完必须改回 false（M1d75 的结论：自测连接会抢占 WCL 的正常流程）。
// M1d129：硬编码 autojoin 只用于早期调试。现在 Wi-Fi 列表/手动连接
// 已可用，必须关闭它：否则开机就会自动连「铁塔之巅」，该 AP 的 EAPOL
// 不接受 msg2，反复重试会把固件逼崩，连手机热点都没机会测试。
static constexpr bool kAutoJoinEnabled = false;

// M1d87：PBKDF2-SHA1 用 hw/Ath10kPsk.hpp 里的自带实现。
// 原打算直接用 itl80211 的 pbkdf2_sha1()，但那个 C 文件没编进本 target，
// nm -u 出现未定义符号 `_pbkdf2_sha1`（kext 会加载失败）。
// M1d86：自测连接目标换成信号最强的 AP（UTF-8 "铁塔之巅"，实测 SNR 47~51），
// 目的是让认证稳定通过，从而真正跑到"关联帧 IE 变体扫描"。
static constexpr const char *kAutoJoinSsid =
    "\xe9\x93\x81\xe5\xa1\x94\xe4\xb9\x8b\xe5\xb7\x85";

// M1d88：联调专用口令。用户明确授权写死用于打通四步握手；
// 发布/交付前必须删除，或改为只从 boot-arg 读取。
static constexpr const char *kAutoJoinPskDefault = "1082550664";

// if_softc 取不到时的计数（诊断：能区分"函数没被调用"与"调用了但拿不到 softc"）
static UInt32 gNewstateSoftcMiss = 0;

// M1-d 连接相关常量
static constexpr UInt32 kMgmtTxBufferBytes   = 2048;   // 单帧负载上限
static constexpr UInt32 kMgmtTxFragmentBytes = 16;     // [addr][len]
static constexpr UInt32 kMgmtTxCommandBytes  = 256;    // HTC + HTT TX 描述符
static constexpr UInt32 kMgmtTxCeTimeoutMs   = 100;    // CE4 消费等待
static constexpr UInt32 kMgmtTxCompTimeoutMs = 300;    // HTT 完成事件等待
static constexpr UInt32 kRxPumpIdleSleepUs   = 2000;   // 泵空闲时的休眠（2 ms）
static constexpr UInt32 kRxPumpMaxIdleLoops  = 30000;  // 最长约 60 秒

// net80211 / Airport 的 RSSI 刻度：0 = IWM_MIN_DBM(-100 dBm)，即 rssi = dBm + 100。
// 固件 MGMT_RX 给的是 SNR（相对底噪），底噪用 getBSSNoise()（-96 dBm）。
// 自提交起的毫秒数（用于"在途帧超时"判定，不依赖 1 Hz tick）
static UInt64 ath10kElapsedMs(UInt64 startAbs)
{
    if (!startAbs)
        return 0;
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - startAbs, &ns);
    return ns / 1000000ULL;
}

static int ath10kRssiFromSnr(UInt32 snr, int noiseDbm)
{
    int rssi = (noiseDbm + (int)snr) + 100;
    return rssi < 0 ? 0 : rssi;
}

// 只收 beacon(0x80) / probe response(0x50)：其它管理帧在 SCAN 状态下
// 也会被 net80211 丢掉，没必要占暂存区。
static bool ath10kIsBeaconOrProbeResp(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 24)
        return false;
    if ((frame[0] & 0x0c) != 0)          // type 必须是 management
        return false;
    const UInt8 subtype = frame[0] & 0xf0;
    return subtype == 0x80 || subtype == 0x50;
}

// M1-d：连接期间需要喂给 net80211 的管理帧
//   0xb0 auth / 0x10 assoc resp / 0x30 reassoc resp / 0xa0 disassoc
//   0xc0 deauth / 0xd0 action
static bool ath10kIsJoinMgmtFrame(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 24)
        return false;
    if ((frame[0] & 0x0c) != 0)
        return false;
    const UInt8 subtype = frame[0] & 0xf0;
    return subtype == 0xb0 || subtype == 0x10 || subtype == 0x30 ||
           subtype == 0xa0 || subtype == 0xc0 || subtype == 0xd0;
}

// 802.11 数据帧的实际 MAC 头长度。
// 固件有时会保留 QoS 位却把 QoS Control 两个字节剥掉（参考实现同样处理：
// 用 LLC 的 AA AA 03 特征反推），这里按同样规则判定，避免 net80211
// 按 26 字节头解析、把后续内容整体错位 2 字节。
static UInt32 ath10kDataHeaderBytes(const UInt8 *frame, UInt32 length)
{
    return Ath10k::dataHeaderBytes(frame, length);   // 纯逻辑，离线自测覆盖
}

// 数据帧是否为 EAPOL（LLC/SNAP: AA AA 03 00 00 00 88 8E）。
// 四步握手唯一的观察点，必须能独立计数（不依赖 MBUF 是否成功分配）。

static bool ath10kIsEapolDataFrame(const UInt8 *frame, UInt32 length)
{
    return Ath10k::isEapolFrame(frame, length);      // 纯逻辑，离线自测覆盖
}

// M1d122：mbuf 级 EAPOL 识别（if_snd 里是完整的以太网帧）。
static bool ath10kMbufIsEapol(mbuf_t m)
{
    if (!m)
        return false;
    const UInt32 length = static_cast<UInt32>(mbuf_len(m));
    if (length < 14)
        return false;
    const UInt8 *p = mtod(m, const UInt8 *);
    return p && p[12] == 0x88 && p[13] == 0x8e;
}

// M1d85（实验）：按变体裁剪关联请求的 IE。
//   variant 0 = 原样；1 = 去掉 HT Capabilities(45)；2 = 再去掉 WMM(221)
// 目的：真机上"认证帧（带厂商 IE）AP 必回、关联帧 AP 从不回"，
// 且已排除帧长/DMA/信道/PMF，剩下的可能就是把关联请求判定为非法的那一个 IE。
// 就地左移压缩，不引入额外缓冲。
static UInt32 ath10kApplyAssocVariant(UInt8 *f, UInt32 length, UInt32 variant)
{
    if (!f || length < 28 || variant == 0)
        return length;
    UInt32 rd = 28, wr = 28;
    while (rd + 2 <= length) {
        const UInt32 len = f[rd + 1];
        if (rd + 2 + len > length)
            break;
        const UInt8 tag = f[rd];
        const bool dropHT = (tag == 45);
        const bool dropWmm = (variant >= 2 && tag == 221);
        if (!dropHT && !dropWmm) {
            if (wr != rd)
                for (UInt32 k = 0; k < 2 + len; ++k)
                    f[wr + k] = f[rd + k];
            wr += 2 + len;
        }
        rd += 2 + len;
    }
    return wr;
}

void Ath10kHal::
stageScanFrame(const Ath10k::WMIScanInfo &info)
{
    // 统计所有进入 MGMT_RX 的管理帧类型（诊断关联响应为何没被处理）
    ++mgmtRxTotal;
    joinStateSinceTick = scanTickCount;
    mgmtRxLastState = static_cast<UInt8>(ic.ic_state > 255 ? 255 : ic.ic_state);
    if (info.mgmtFrame && info.mgmtFrameLength >= 24) {
        const UInt8 st = info.mgmtFrame[0] & 0xf0;
        mgmtRxLastSubtype = st;
        mgmtRxHist[mgmtRxHistPos & 15] = st;
        ++mgmtRxHistPos;
        if (st == 0xb0) ++mgmtRxAuth;
        else if (st == 0x10 || st == 0x30) {
            ++mgmtRxAssocResp;
            ++assocRespCount;
            assocRespSeen = true;
            assocRetryWanted = false;
            assocVariantResp = assocVariantSent;
            if (info.mgmtFrameLength >= 30) {
                assocRespCap = static_cast<UInt32>(info.mgmtFrame[24]) |
                               (static_cast<UInt32>(info.mgmtFrame[25]) << 8);
                assocRespStatus = static_cast<UInt32>(info.mgmtFrame[26]) |
                                  (static_cast<UInt32>(info.mgmtFrame[27]) << 8);
                assocRespAid = static_cast<UInt32>(info.mgmtFrame[28]) |
                               (static_cast<UInt32>(info.mgmtFrame[29]) << 8);
            }
        }
        else if (st == 0xc0) {
            ++mgmtRxDeauth;
            // AP deauth 后固件里的 peer 已失效；继续复用旧 peer id 会
            // 让下一次 auth/assoc 以 reason 6 被踢。清空本 BSSID 缓存，
            // 下一次连接必须重新 PEER_CREATE。
            peerMapped = false;
            peerId = 0xffff;
            peerVdevId = 0xff;
            peerMapMacValid = false;
            peerCacheUsed = 0;
            if (info.mgmtFrameLength >= 26) {
                mgmtRxDeauthReason = static_cast<UInt32>(info.mgmtFrame[24]) |
                                     (static_cast<UInt32>(info.mgmtFrame[25]) << 8);
                for (UInt32 i = 0; i < 6; ++i) {
                    mgmtRxDeauthSource[i] = info.mgmtFrame[10 + i];
                    mgmtRxDeauthBssid[i] = info.mgmtFrame[16 + i];
                }
            }
        }
        else ++mgmtRxOther;
    }

    if (ic.ic_state <= IEEE80211_S_INIT) {
        ++scanFeedSkipped;
        scanFeedStatus = "skipped-init-state";
        return;
    }
    const bool scannable = ath10kIsBeaconOrProbeResp(info.mgmtFrame, info.mgmtFrameLength);
    const bool joinable = joinEnabled &&
        ath10kIsJoinMgmtFrame(info.mgmtFrame, info.mgmtFrameLength);
    if (!scannable && !joinable) {
        scanFeedStatus = "not-supported-mgmt";
        return;
    }
    // 认证/关联响应只在连接状态中出现；不能留到下一轮扫描收尾才喂，
    // 否则 net80211 永远停在 AUTH，AP 随后以 reason 6 踢掉。
    if (joinable && !scannable && ic.ic_state >= IEEE80211_S_AUTH) {
        feedScanFrameTo80211(info.mgmtFrame, info.mgmtFrameLength,
                             info.mgmtChannel, info.mgmtSnr);
        return;
    }
    if (info.mgmtFrameLength > kScanStageFrameBytes ||
        scanStageCount >= kScanStageMaxFrames) {
        // 超长帧（带一堆 VHT/HE IE）或本轮帧太多：丢掉但留计数，便于判读
        ++scanStageOverflow;
        scanFeedStatus = "stage-overflow";
        return;
    }

    ScanStageFrame &slot = scanStage[scanStageCount++];
    slot.length = (UInt16)info.mgmtFrameLength;
    slot.channel = info.mgmtChannel;
    slot.snr = info.mgmtSnr;
    bcopy(info.mgmtFrame, slot.data, info.mgmtFrameLength);
}

bool Ath10kHal::
feedScanFrameTo80211(const UInt8 *frame, UInt32 length, UInt32 channel, UInt32 snr)
{
    ++scanFeedAttempts;

    if (ic.ic_state <= IEEE80211_S_INIT) {
        ++scanFeedSkipped;
        scanFeedStatus = "skipped-init-state";
        return false;
    }
    const bool scannable = ath10kIsBeaconOrProbeResp(frame, length);
    const bool joinable = joinEnabled && ath10kIsJoinMgmtFrame(frame, length);
    if (!scannable && !joinable) {
        scanFeedStatus = "not-supported-mgmt";
        return false;
    }
    if (joinable && !scannable)
        ++joinFeedOk;

    unsigned int maxChunks = 1;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, &maxChunks, &m) != 0 || m == nullptr) {
        scanFeedStatus = "mbuf-alloc-failed";
        return false;
    }
    mbuf_setlen(m, length);
    mbuf_pkthdr_setlen(m, length);
    void *dst = mtod(m, void *);
    if (!dst) {
        mbuf_freem(m);
        scanFeedStatus = "mbuf-mtod-failed";
        return false;
    }
    bcopy(frame, dst, length);

    // M1d80：事件里给的就是信道号（参考 Ath10kWMI.hpp:620 `mgmtChannel=...`），
    // 不能再过一次 wmiFreqToChannel() —— 那会把 1..196 全部折算成 0，
    // 让 net80211 的信道一致性检查（ieee80211_input.c:1901）整条失效。
    struct ieee80211_rxinfo rxi;
    bzero(&rxi, sizeof(rxi));
    // rxi_chan 参与 net80211 的信道一致性检查，必须给真实信道号
    rxi.rxi_chan = channel <= 255 ? static_cast<uint8_t>(channel) : 0;
    rxi.rxi_rssi = ath10kRssiFromSnr(snr, getBSSNoise());
    if (ic.ic_max_rssi && rxi.rxi_rssi > (int)ic.ic_max_rssi)
        rxi.rxi_rssi = ic.ic_max_rssi;

    struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
    struct ieee80211_node *ni = ieee80211_find_rxnode(&ic, wh);
    if (!ni) {
        mbuf_freem(m);
        scanFeedStatus = "find-rxnode-failed";
        return false;
    }

    // ieee80211_input 会接管并释放 mbuf；ni 的引用计数由我们还。
    // 对 beacon/probe response，net80211 内部会再 alloc/find 真正的 BSS 节点。
    const bool outermost = !in80211Input;
    in80211Input = true;
    ieee80211_input(&ic.ic_ac.ac_if, m, ni, &rxi);
    in80211Input = false;
    ieee80211_release_node(&ic, ni);
    if (outermost && !joinSequenceActive)
        drainDeferredRxFrames();

    ++scanFeedOk;
    scanFeedStatus = "fed";
    return true;
}

void Ath10kHal::
feedStagedScanFrames()
{
    // 重入保护：net80211 喂帧过程中可能回调 if_start 发管理帧（auth→assoc），
    // 那条路径会间接再次触发泵与暂存；这里不允许递归喂。
    if (feedingFrames)
        return;
    feedingFrames = true;
    for (UInt32 i = 0; i < scanStageCount; ++i) {
        ScanStageFrame &slot = scanStage[i];
        // 每喂一帧都可能追加新的暂存项，scanStageCount 会变，用 i 而不是缓存值
        if (i >= scanStageCount)
            break;
        feedScanFrameTo80211(slot.data, slot.length, slot.channel, slot.snr);
    }
    scanStageCount = 0;
    feedingFrames = false;
}

// 一轮扫描的收尾。注意：这里**故意不调用 ieee80211_end_scan()**。
// end_scan 的 notfound 分支会 next_scan → newstate(SCAN) → 立刻重排下一轮，
// 而 runWMIScan() 在 CE3 提交失败时会立即返回，于是形成毫秒级自旋：
// 每圈都做 free_allnodes + ~150 次 setProperty + 若干 IOLog + thread_call enter，
// 几十秒就能把整机拖死（r0 真机卡死的原因）。r1 只发 SCAN_DONE 事件。
// WCL 接受连接请求后的直接回调（不经过 ic->ic_newstate 派发）。
void Ath10kHal::
kickJoinTrigger()
{
    if (!joinEnabled || shuttingDown || !attached)
        return;
    // M1d45 自愈：joinStage == 0 说明上次触发没有建立任何固件状态
    //（没有 VDEV_START/PEER_CREATE），属于纯粹的"卡在已触发"。
    // 这种状态必须允许用户重新点选，否则一次失败就永久失效。
    if (joinTriggered && joinStage == 0) {
        ++joinStuckResets;
        joinTriggered = false;
        joinTriggerPending = false;
        joinStatus = "kick-recovered-from-stuck";
        IOLog("Ath10kHal: 连接触发器卡在已触发（stage=0），本次点击重新放行 #%u\n",
              joinStuckResets);
    }
    if (joinTriggerPending || joinTriggered) {
        joinStatus = "kick-ignored-already";
        return;
    }
    const bool wantBssid = (ic.ic_flags & IEEE80211_F_DESBSSID) != 0;
    IOLog("Ath10kHal: kickJoinTrigger joinReq=%d desEsslen=%d desBssid=%d\n",
          (int)ic.ic_wcl_join_requested, (int)ic.ic_des_esslen, (int)wantBssid);
    if (!(ic.ic_wcl_join_requested || ic.ic_des_esslen != 0)) {
        joinStatus = "kick-no-request";
        return;
    }
    joinNextAllowedTick = scanTickCount + 10;
    if (hasJoinTarget()) {
        ++joinTriggerCount;
        joinTriggerPending = true;
        joinTriggerTick = scanTickCount;
        joinStatus = "join-trigger-kick";
        IOLog("Ath10kHal: kickJoinTrigger 命中目标 AP，排队 end_scan\n");
        queueScanWork();
        publishScanResultsProperties();
        return;
    }
    ++joinTargetMisses;
    joinStatus = "kick-no-target";
    IOLog("Ath10kHal: kickJoinTrigger 未在 ic_tree 找到目标 AP\n");
    publishScanResultsProperties();
}

// 1 Hz 节拍里检查连接请求：目标 AP 已进 ic_tree 就排一次 worker 执行 end_scan
// （不在 workloop 上做重活：WMI 提交与发帧都是阻塞的）
void Ath10kHal::
checkJoinTrigger()
{
    if (!joinEnabled || shuttingDown || !attached)
        return;
    if (joinTriggered || joinTriggerPending)
        return;
    ++joinTriggerChecks;
    if (ic.ic_state != IEEE80211_S_SCAN)
        return;
    if (!(ic.ic_wcl_join_requested || ic.ic_des_esslen != 0))
        return;
    if (scanTickCount < joinNextAllowedTick)
        return;                        // 失败重试也要 ≥10 s 间隔，避免重演 r0 自旋
    if (!hasJoinTarget()) {
        ++joinTargetMisses;            // ic_tree 里还没有目标 AP
        return;
    }
    ++joinTriggerCount;
    joinNextAllowedTick = scanTickCount + 10;
    joinTriggerPending = true;
    joinTriggerTick = scanTickCount;
    joinStatus = "join-trigger-queued";
    queueScanWork();
}

void Ath10kHal::
runScanCompletion()
{
    // M1d49：这里**不再**每轮清节点。
    // iwx/iwm 都不在扫描结束时清（net80211 的 begin_scan 才清），每轮清会让
    // ic_tree 与菜单列表抖动：某一轮没抓到目标 AP，节点就消失，
    // macOS 随即报"找不到该网络"。清理由"新的扫描请求"触发（见 scanTick）。

    // 2) 兜底保证 ic_bss->ni_chan 合法（喂帧时用 rxi_chan，这里只防 nullptr）
    struct ieee80211_channel *chan = firstActiveScanChannel();
    if (ic.ic_bss && chan &&
        (ic.ic_bss->ni_chan == IEEE80211_CHAN_ANYC ||
         ic.ic_bss->ni_chan == nullptr ||
         ic.ic_bss->ni_chan->ic_flags == 0)) {
        ic.ic_bss->ni_chan = chan;
    }

    // 3) 喂帧：不持 workloop 锁（if_input 内部会自己取 _fCommandGate；
    //    与 iwx 的 RX task 上下文一致）
    feedStagedScanFrames();

    // 4) 收尾分两种：
    //   a) 有连接请求（用户选了网络）→ 交给 net80211 的 end_scan 去 choose_bss，
    //      成功后 node_join_bss → 进 AUTH，由连接命令链接住；
    //   b) 没有连接请求 → 只发 SCAN_DONE，**不调用 end_scan**，
    //      避免 r0 那种"失败→立刻重扫"的无退避自旋。
    lastScanRoundEndTick = scanTickCount;

    if (ic.ic_state == IEEE80211_S_SCAN) {
        const bool wantJoin = joinEnabled &&
            (ic.ic_wcl_join_requested || ic.ic_des_esslen != 0);
        if (wantJoin) {
            joinStatus = "scan-complete-join-requested";
            ieee80211_end_scan(&ic.ic_ac.ac_if);
        } else if (ic.ic_event_handler) {
            ++scanDoneEvents;
            ic.ic_event_handler(&ic, IEEE80211_EVT_SCAN_DONE, &scanWorkSeq);
        }
    } else if (ic.ic_state == IEEE80211_S_RUN && ic.ic_event_handler) {
        // 关联态后台扫描：只通知 WCL 扫描完成，不能走 end_scan/状态机。
        ++scanDoneEvents;
        ic.ic_event_handler(&ic, IEEE80211_EVT_SCAN_DONE, &scanWorkSeq);
    }
}

struct ieee80211_channel *Ath10kHal::
firstActiveScanChannel()
{
    for (UInt32 i = 0; i <= IEEE80211_CHAN_MAX; ++i) {
        if (!ic.ic_channels[i].ic_flags)
            continue;
        if ((ic.ic_chan_active[i >> 3] & (1u << (i & 7))) == 0)
            continue;
        return &ic.ic_channels[i];
    }
    return nullptr;
}

bool Ath10kHal::
queueScanWork()
{
    if (shuttingDown || !attached) {
        scanFeedStatus = "not-attached";
        return false;
    }
    if (scanDisabled) {
        scanFeedStatus = "disabled-by-boot-arg";
        return false;
    }
    if (scanWorkRunning || scanWorkQueued) {
        // end_scan → next_scan 会在当前 worker 里重新请求一次扫描
        scanWorkRerun = true;
        return true;
    }
    if (!scanCall) {
        // ONCE：如果在自己回调里再次 thread_call_enter，重排会推迟到本次返回之后，
        // 避免同一个 thread call 并行两次（两次并发扫描会抢 CE3，直接坏事）。
        scanCall = thread_call_allocate_with_options(scanWorkEntry, this,
                                                     THREAD_CALL_PRIORITY_USER,
                                                     THREAD_CALL_OPTIONS_ONCE);
        if (!scanCall) {
            scanFeedStatus = "thread-call-unavailable";
            return false;
        }
    }
    scanWorkQueued = true;
    thread_call_enter(scanCall);
    return true;
}

void Ath10kHal::
scanWorkEntry(thread_call_param_t param0, thread_call_param_t)
{
    auto *self = static_cast<Ath10kHal *>(param0);
    if (self)
        self->runScanWork();
}

// 一轮完整扫描：前置命令 → WMI START_SCAN（帧在此期间暂存）→ 喂帧 → SCAN_DONE。
// 全程跑在 thread_call 线程上，不占用 workloop；失败只退避，绝不重入自旋。
void Ath10kHal::
runScanWork()
{
    // 双保险：即使 thread call 被并行重排，也绝不允许两轮扫描同时在跑
    if (scanWorkRunning) {
        scanWorkRerun = true;
        return;
    }
    scanWorkRunning = true;
    scanWorkQueued = false;
    scanWorkSeq = ic.ic_wcl_scan_seq;
    scanRoundStartTick = scanTickCount;
    auto finishScanWork = [this]() {
        publishScanResultsProperties();
        emitDriverReady();          // handler 晚装时在这里补发（只发一次）
        scanAbortRequested = false;
        scanWorkRunning = false;
        if (scanWorkRerun) {
            scanWorkRerun = false;
            queueScanWork();
        }
    };

    if (shuttingDown || !attached) {
        scanFeedStatus = "aborted-detaching";
    } else if (scanDisabled) {
        scanFeedStatus = scanSelfFused ? "disabled-self-fused" : "disabled-by-boot-arg";
    } else if (ic.ic_state != IEEE80211_S_SCAN &&
               ic.ic_state != IEEE80211_S_RUN) {
        scanFeedStatus = "not-scan-state";
    } else {
        const UInt32 feedBefore = scanFeedOk;
        bool abortedForJoin = false;

        // -1) 连接触发：用户选了网络且 ic_tree 里已有目标 AP 时，
        //     直接走 net80211 的 end_scan 去选 BSS → AUTH。
        //     不能只依赖"某一轮扫描结束时"触发：点选网络的时刻可能没有扫描在跑。
        // M1d46：不再只依赖 joinTriggerPending 这一个易丢的交接标志。
        // 只要"有连接请求 + 处于 SCAN + 尚未触发"，worker 就负责触发 end_scan；
        // pending 在状态已变时也不再被静默吞掉，而是留下状态串。
        const bool joinWanted = joinEnabled &&
            (ic.ic_wcl_join_requested || ic.ic_des_esslen != 0);
        if (joinTriggerPending ||
            (joinWanted && !joinTriggered && ic.ic_state == IEEE80211_S_SCAN)) {
            joinTriggerPending = false;
            if (ic.ic_state != IEEE80211_S_SCAN) {
                joinStatus = "join-trigger-state-changed";
                IOLog("Ath10kHal: 连接触发时状态已不是 SCAN（state=%d），等下次\n",
                      (int)ic.ic_state);
            } else if (joinTriggersForSeq >= kJoinMaxAttemptsPerRequest) {
                joinStatus = "join-trigger-cap";
                finishScanWork();
                return;
            } else if (!hasJoinTarget()) {
                ++joinTargetMisses;
                joinStatus = "join-trigger-no-target";
                // 不 return：本轮继续扫描，把目标 AP 扫进 ic_tree
            } else {
                ++joinTriggersForSeq;
                joinTriggered = true;
                joinTriggerTick = scanTickCount;
                ++joinEndScanCalls;
                joinStatus = "end-scan-triggered";
                IOLog("Ath10kHal: JOIN 触发 end_scan（选 BSS → AUTH）第 %u 次\n",
                      joinEndScanCalls);
                ieee80211_end_scan(&ic.ic_ac.ac_if);
                joinPostEndScanState = static_cast<UInt32>(ic.ic_state);
                joinStatus = (ic.ic_state == IEEE80211_S_SCAN)
                                 ? "end-scan-no-bss" : "end-scan-left-scan";
                IOLog("Ath10kHal: end_scan 返回，state=%d（%s）\n",
                      (int)ic.ic_state, joinStatus);
                finishScanWork();
                return;
            }
        }

        // 0) 运行期先确认 target 还醒着（SOC 睡下去后所有 CE 寄存器读会变 0xDEADBEEF）
        bool ready = true;
        if (!ensureTargetAwake("scan")) {
            scanFeedStatus = "target-asleep";
            ready = false;
        }

        // 1) 固件前置：chain mask + 信道表（bring-up 已下发，失败时才补）
        if (!ready) {
            // 已在上面定性，跳过后续命令
        } else if (!pdevSetupOk && !runWMIPdevSetup()) {
            scanFeedStatus = "pdev-setup-failed";
            ready = false;
        } else if (!scanSetupOk && !runWMIScanSetup()) {
            scanFeedStatus = "chan-list-failed";
            ready = false;
        }

        // 2) 固件扫描；MGMT_RX 在 applyScanInfo 里只做暂存
        scanStageCount = 0;
        bool ok = false;
        if (ready) {
            ++scanRounds;
            ok = runWMIScan();
            abortedForJoin = scanAbortRequested;
            if (!ok)
                scanFeedStatus = scanStatus ? scanStatus : "scan-failed";
            else if (scanStageCount == 0)
                scanFeedStatus = "round-complete-no-frames";
        }

        // 3) 收尾：连接准备已请求中止时，不调用 end_scan/SCAN_DONE，
        //    否则会在连接 worker 已启动后再次触发 net80211 状态迁移。
        if (abortedForJoin) {
            scanFeedStatus = "aborted-for-join";
            scanStarted = false;
            scanCompleted = false;
            scanFailStreak = 0;
            scanNextAllowedTick = scanTickCount;
        } else {
            runScanCompletion();
            scanNodes = ic.ic_nnodes;
        }

        // 4) 退避：成功后 ≥10 s 才允许下一轮；失败 5 s 起按连续失败次数线性退避（≤35 s）
        if (abortedForJoin) {
            // 连接 worker 正在接管；若连接失败，下一轮可立即重扫。
        } else if (ok) {
            scanFailStreak = 0;
            scanNextAllowedTick = scanTickCount + kScanGapTicks;
        } else {
            if (scanFailStreak < 6)
                ++scanFailStreak;
            scanNextAllowedTick = scanTickCount + kScanBackoffBaseTicks + scanFailStreak * 5;
            if (scanNextAllowedTick > scanTickCount + kScanBackoffMaxTicks)
                scanNextAllowedTick = scanTickCount + kScanBackoffMaxTicks;

            // 通路级故障（CE3/WMI/前置命令）：立刻熔断，不赌重试
            if (ath10kScanFailureIsFatal(scanFeedStatus) && !scanDisabled) {
                scanDisabled = true;
                scanSelfFused = true;
                IOLog("Ath10kHal: M1-c3 scan self-fused (fatal status=%s)\n",
                      scanFeedStatus ? scanFeedStatus : "?");
            }
            // 软失败（超时等）连续 3 轮也熔断：反复超时同样说明通路不正常
            else if (scanFailStreak >= 3 && !scanDisabled) {
                scanDisabled = true;
                scanSelfFused = true;
                IOLog("Ath10kHal: M1-c3 scan self-fused after %u failed rounds (status=%s)\n",
                      scanFailStreak, scanFeedStatus ? scanFeedStatus : "?");
            }
        }

        if (ic.ic_wcl_scan_requested)
            ++scanBudget.rounds;
        IOLog("Ath10kHal: M1-c3 scan round=%u ok=%d fed=%u status=%s nodes=%u fail-streak=%u req-rounds=%u\n",
              scanRounds, (int)ok, scanFeedOk - feedBefore,
              scanFeedStatus ? scanFeedStatus : "?", scanNodes, scanFailStreak,
              scanBudget.rounds);
    }

    finishScanWork();
}

// 1 Hz 定时器回调（workloop 线程，只做调度判断，绝不阻塞、不碰硬件）
void Ath10kHal::
scanTimerAction(OSObject *owner, IOTimerEventSource *timer)
{
    auto *self = static_cast<Ath10kHal *>(owner);
    if (!self)
        return;
    ++self->scanTickCount;
    if (!self->shuttingDown && timer)
        timer->setTimeoutMS(1000);
    self->scanTick();
}

void Ath10kHal::
scanTick()
{
    if (shuttingDown || !attached)
        return;

    ++scanTimerFires;
    // M1d133：WCL 每接受一次扫描请求就递增 ic_wcl_scan_seq。代次变化 =
    // 新请求，必须给它自己的 kScanMaxRoundsPerReq 预算；否则连续请求会被
    // ic_wcl_scan_requested 的 0→1 边沿合并，第 3 次起被静默丢弃，
    // 只能等 20 s 超时（真机 wcl-scan-last-status=kIOReturnTimeout）。
    Ath10k::observeScanRequest(scanBudget, ic.ic_wcl_scan_seq);
    // M1d98：陈旧 join 触发复位。
    // 真机现象：joinTriggered=1、joinStage=0、join-status=mgmt-tx-busy，
    // WCL 一直 pending/隐藏列表；旧的 watchdog 要求没有 scan worker 在跑，
    // 而 WCL 会持续请求扫描，导致条件永远不成立。
    if (joinTriggered && joinStage == 0 && joinTriggerTick != 0 &&
        (scanTickCount - joinTriggerTick) > 10) {
        ++joinStuckResets;
        joinTriggered = false;
        joinTriggerPending = false;
        joinStage = 0;
        assocRetryWanted = false;
        joinStatus = "join-trigger-stale-reset";
        // 清掉过期的 WCL 目标，让下一轮走正常广播扫描/列表。
        ic.ic_wcl_join_requested = false;
        ic.ic_des_esslen = 0;
        bzero(ic.ic_des_essid, sizeof(ic.ic_des_essid));
        ic.ic_flags &= ~IEEE80211_F_DESBSSID;
        IOLog("Ath10kHal: stale join trigger reset (age=%u s)\n",
              scanTickCount - joinTriggerTick);
    }
    // M1-d 教训：HAL 侧计数原来只在"每轮扫描结束"时发布，点击连接期间
    // 可能长时间没有扫描轮 → ioreg 里读到的是几十秒前的旧值。
    // 这里每 tick（1 Hz）刷新一次，保证观测到的是实时状态。
    publishScanResultsProperties();

    // M1d101：WCL/其他路径会把 ic_psk 覆盖成它自己的 PMK；只要目标仍是
    // 「铁塔之巅」且 PTK 还没装，就恢复我们 PBKDF2 推导的 PMK。
    if (forceAutoJoinPsk && autoJoinPmkValid && autoJoinApplied &&
        keyPairInstalled == 0) {
        const UInt32 len = static_cast<UInt32>(strlen(kAutoJoinSsid));
        const bool targetMatch =
            ic.ic_des_esslen == len &&
            memcmp(ic.ic_des_essid, kAutoJoinSsid, len) == 0;
        if (targetMatch &&
            memcmp(ic.ic_psk, autoJoinPmk, sizeof(autoJoinPmk)) != 0) {
            bcopy(autoJoinPmk, ic.ic_psk, sizeof(autoJoinPmk));
            ic.ic_flags |= IEEE80211_F_PSK;
            ++autoJoinPskReasserts;
            IOLog("Ath10kHal: restored PBKDF2 PMK (ic_psk was overwritten) #%u\n",
                  autoJoinPskReasserts);
        }
        // M1d108：关联成功时若 RSNON 尚未建立，net80211 可能把
        // ni_rsn_supp_state 留在 RSNA_SUPP_INITIALIZE，随后 msg1 被直接丢弃。
        // 在 RUN 后补齐 net80211 本应设置的两个不变量。
        struct ieee80211_node *ni = ic.ic_bss;
        if (targetMatch && ic.ic_state == IEEE80211_S_RUN && ni &&
            ni->ni_rsnakms != 0 &&
            !ieee80211_is_8021x_akm((enum ieee80211_akm)ni->ni_rsnakms)) {
            if (!(ni->ni_flags & IEEE80211_NODE_PMK)) {
                bcopy(ic.ic_psk, ni->ni_pmk, IEEE80211_PMK_LEN);
                ni->ni_flags |= IEEE80211_NODE_PMK;
                ++niPmkRepairs;
                IOLog("Ath10kHal: repaired ni_pmk from ic_psk #%u\n", niPmkRepairs);
            }
            if (!(ni->ni_flags & IEEE80211_NODE_RSN_NEW_PTK)) {
                ni->ni_flags |= IEEE80211_NODE_RSN_NEW_PTK;
                ++rsnNewPtkRepairs;
            }
            if (ni->ni_rsn_supp_state == RSNA_SUPP_INITIALIZE) {
                ni->ni_rsn_supp_state = RSNA_SUPP_PTKSTART;
                ++rsnSuppRepairs;
                IOLog("Ath10kHal: repaired RSN supp state INITIALIZE->PTKSTART #%u\n",
                      rsnSuppRepairs);
            }
        }
    }

    // M1d65：联调自测连接（等价于用户在 UI 里点选目标网络）。
    // 只在接口已经跑起来、且 WCL 还没给过目标 SSID 时执行一次。
    if (kAutoJoinEnabled && !autoJoinApplied &&
        (ic.ic_ac.ac_if.if_flags & IFF_RUNNING) && ic.ic_state >= IEEE80211_S_INIT)
        applyAutoJoin();

    // M1-d：WCL 在 setHardwareAddress() 里置 ic_wcl_mac_reconfig，并等着驱动补一条
    // DRIVER_READY 来确认（consumeMacReconfiguration）。只发一次的话这个标志永远
    // 卡在 1，WCL 会把后续的连接请求"延后"、连扫描请求都不再下发 ——
    // 真机表现就是"点了网络毫无反应、驱动侧计数全 0"。
    if (ic.ic_wcl_mac_reconfig) {
        if (scanTickCount >= macReconfigNextTick && macReconfigAcks < 8) {
            ++macReconfigAcks;
            macReconfigNextTick = scanTickCount + 2;
            IOLog("Ath10kHal: MAC reconfig pending, re-emit DRIVER_READY #%u\n",
                  macReconfigAcks);
            emitDriverReady(true);
        }
    } else if (macReconfigAcks) {
        IOLog("Ath10kHal: MAC reconfig confirmed after %u DRIVER_READY\n", macReconfigAcks);
        macReconfigAcks = 0;
    }

    // 新的 WCL 扫描请求必须解除“连续失败自熔断”，否则电源重启/切换
    // 网络后菜单栏永远空列表（scan-self-fused=1）。
    if (ic.ic_wcl_scan_seq != lastWclScanSeq) {
        lastWclScanSeq = ic.ic_wcl_scan_seq;
        if (scanSelfFused) {
            scanDisabled = false;
            scanSelfFused = false;
            scanFailStreak = 0;
            scanFeedStatus = "self-fused-reset";
            IOLog("Ath10kHal: 新 WCL 扫描请求，解除扫描自熔断\n");
        }
    }
    if (scanDisabled) {
        if (scanRounds == 0)
            scanFeedStatus = scanSelfFused ? "disabled-self-fused" : "disabled-by-boot-arg";
        return;
    }
    if (!hardwareProbed)
        return;                        // bring-up 未完成前不做任何硬件访问

    // M1d97：WCL 扫描请求完成看门狗。
    // WCL 每次扫描只有约 20 s 预算；如果驱动因为 AUTH/ASSOC 卡住或扫描
    // 线程异常没有发出 SCAN_DONE，WCL 会超时并清空 Wi-Fi 列表。
    // 这里对每个请求最多补发一次 SCAN_DONE（12 s < 20 s）。
    {
        const bool scanReq = ic.ic_wcl_scan_requested != 0;
        if (scanReq && !scanRequestedPrev) {
            wclScanSeenTick = scanTickCount;
            wclScanWatchdogDone = false;
            IOLog("Ath10kHal: WCL scan request start tick=%u\n", scanTickCount);
        }
        if (!scanReq) {
            scanRequestedPrev = false;
            wclScanWatchdogDone = false;
        } else {
            if (!wclScanWatchdogDone &&
                (scanTickCount - wclScanSeenTick) >= 12) {
                if (ic.ic_event_handler) {
                    ic.ic_event_handler(&ic, IEEE80211_EVT_SCAN_DONE, &ic.ic_wcl_scan_seq);
                    ++scanWatchdogDone;
                    IOLog("Ath10kHal: WCL scan watchdog sent SCAN_DONE "
                          "(state=%d rounds=%u)\n",
                          (int)ic.ic_state, scanRounds);
                }
                wclScanWatchdogDone = true;
            }
            scanRequestedPrev = true;
        }
    }

    // M1d97：AUTH/ASSOC 卡死看门狗。
    // 关联响应/msg2 丢失时 net80211 会停在 AUTH/ASSOC，scanTick 又因
    // state != SCAN 不再扫描，形成“列表永久为空”的死锁。
    if ((ic.ic_state == IEEE80211_S_AUTH || ic.ic_state == IEEE80211_S_ASSOC) &&
        joinStateSinceTick != 0 &&
        (scanTickCount - joinStateSinceTick) > 15 && !shuttingDown) {
        ++joinStateWatchdogResets;
        joinStatus = "join-state-watchdog";
        joinTriggered = false;
        joinTriggerPending = false;
        joinStage = 0;
        IOLog("Ath10kHal: JOIN state watchdog: state=%d stuck %u s -> SCAN\n",
              (int)ic.ic_state, scanTickCount - joinStateSinceTick);
        if (ic.ic_newstate)
            (void)ic.ic_newstate(&ic, IEEE80211_S_SCAN, -1);
        joinStateSinceTick = scanTickCount;
    }

    // M1d126：有些 AP 在 msg1/msg3 阶段会静默丢掉 msg2，net80211 停在
    // RUN 但 keyPairInstalled=0。8 秒还没有 PTK 就强制回 SCAN 重新关联，
    // 避免用户只能手动重启。
    if (ic.ic_state == IEEE80211_S_RUN && !firmwareCrash &&
        (ic.ic_flags & IEEE80211_F_RSNON) &&
        keyPairInstalled == 0 && joinStateSinceTick != 0 &&
        (scanTickCount - joinStateSinceTick) > 8 && !shuttingDown) {
        ++runKeyWatchdogResets;
        joinStatus = "run-key-watchdog";
        joinTriggered = false;
        joinTriggerPending = false;
        joinStage = 0;
        IOLog("Ath10kHal: RUN no-key watchdog: stuck %u s -> SCAN\n",
              scanTickCount - joinStateSinceTick);
        if (ic.ic_newstate)
            (void)ic.ic_newstate(&ic, IEEE80211_S_SCAN, -1);
        joinStateSinceTick = scanTickCount;
    }

    bool dataTxRecoveryWanted = false;
    if (txQueueLock && IOLockTryLock(txQueueLock)) {
        dataTxRecoveryWanted = dataTxRecoveryRequested;
        IOLockUnlock(txQueueLock);
    }
    if (dataTxRecoveryWanted && !firmwareCrash && !shuttingDown &&
        joinStage >= 7) {
        joinStatus = "data-tx-recovery";
        joinTriggered = false;
        joinTriggerPending = false;
        joinStage = 0;
        IOLog("Ath10kHal: 数据 TX 停滞，强制回 SCAN 等待 PEER/VDEV 清理\n");
        if (ic.ic_newstate)
            (void)ic.ic_newstate(&ic, IEEE80211_S_SCAN, -1);
        joinStateSinceTick = scanTickCount;
    }

    // M1d43：运行期 RX 泵是有界的（空闲约 10 分钟会自行退出）。一旦进入
    // AUTH/ASSOC/RUN 而泵已经退出，数据帧（含 EAPOL #3）就再也没人取，
    // 四步握手会永远停住。这里做兜底重启（幂等，泵在跑时直接返回）。
    if (ic.ic_state >= IEEE80211_S_AUTH && !rxPumpIsRunning())
        startRxPump();

    // M1d95：关联响应丢失时，只重发**原始关联请求**，不重跑整条连接链。
    // scanTick 在 workloop 上，只置位；真正的 HTT TX 交给 txCall。
    if (assocRetryEnabled && !joinAssocVariants &&
        ic.ic_state == IEEE80211_S_ASSOC && !assocRespSeen &&
        assocOriginalLength >= 28 &&
        assocOriginalLength <= sizeof(assocOriginalBuffer) &&
        assocTxCount > 0 && assocTxCount < 3 &&
        scanTickCount > assocLastTxTick &&
        txFrameBuffer.allocated() && !assocRetryWanted) {
        assocRetryWanted = true;
        scheduleTxService();
    }

    // M1d85（实验）：ASSOC 状态下如果 1 秒内没等到关联响应，就用下一个 IE 变体重发。
    // net80211 的认证/关联只发一次、超时约 5 s 就退回扫描；这里补一次重发，
    // 既能让"变体扫描"在开机后一轮内跑完，也顺便验证"帧丢失"的可能性。
    if (joinAssocVariants && ic.ic_state == IEEE80211_S_ASSOC &&
        assocOriginalLength >= 28 &&
        assocOriginalLength <= sizeof(assocOriginalBuffer) &&
        assocTxCount > 0 && assocTxCount < 6 &&
        scanTickCount > assocLastTxTick &&
        wmiTxBuffer.allocated() && txFrameBuffer.allocated() &&
        txQueueLock && IOLockTryLock(txQueueLock)) {
        if (!mgmtRetryPending) {
            auto *w = static_cast<UInt8 *>(txFrameBuffer.virtualAddress());
            bcopy(assocOriginalBuffer, w, assocOriginalLength);
            const UInt32 variant = assocTxCount % 3;
            const UInt32 len = ath10kApplyAssocVariant(w, assocOriginalLength, variant);
            assocVariantSent = variant;
            assocLastTxTick = scanTickCount;
            ++assocTxCount;
            IOLog("Ath10kHal: 关联帧变体重发 #%u variant=%u len=%u\n",
                  assocTxCount, variant, len);
            submitMgmtFrame(static_cast<const UInt8 *>(w), len);
    
        }
        if (txQueueLock)
            IOLockUnlock(txQueueLock);
    }

    if (ic.ic_state != IEEE80211_S_SCAN)
        return;

    // M1d45：触发状态看门狗。若 pending/triggered 置位超过 15 秒且没有任何
    // 扫描 worker 在跑（说明触发链在中途丢了），强制复位，避免永久失效。
    if (joinTriggerPending || joinTriggered) {
        const UInt32 since = scanTickCount - joinTriggerTick;
        if (!scanWorkRunning && !scanWorkQueued && since > 15) {
            ++joinWatchdogResets;
            ++joinStuckResets;
            joinTriggered = false;
            joinTriggerPending = false;
            joinStage = 0;
            joinStatus = "join-watchdog-reset";
            IOLog("Ath10kHal: 连接触发状态超过 %u s 未推进，看门狗复位 #%u\n",
                  since, joinWatchdogResets);
        }
    }

    // M1-d：连接请求优先，且不受开机静默期限制（用户明确点了连接）。
    checkJoinTrigger();
    if (joinTriggerPending || joinTriggered)
        return;

    // M1-d 真机实测：开机静默期（60 秒）会吞掉系统头几次扫描请求，
    // 它们 20 秒超时后 macOS 会认为这块网卡扫不了（点选网络无反应）。
    // 扫描路径现在已有界（每请求 1 轮、失败自熔断），静默期只保留给自发起扫描。
    if (!ic.ic_wcl_scan_requested && scanTickCount < kScanGraceTicks)
        return;

    if (scanWorkRunning) {
        // 卡轮看门狗：一轮正常 ≤12 s，超过 40 s 说明扫描线程卡在硬件访问里。
        // 这时停掉调度并留下痕迹（线程本身可能已经不可恢复）。
        if (scanRoundStartTick != 0 &&
            (scanTickCount - scanRoundStartTick) > kScanRoundHangTicks &&
            !scanDisabled) {
            scanDisabled = true;
            scanSelfFused = true;
            IOLog("Ath10kHal: M1-c3 scan round exceeded %u s, scanning disabled\n",
                  kScanRoundHangTicks);
        }
        return;
    }
    if (scanWorkQueued)
        return;
    // M1-d 真机实测：系统会以数秒间隔连续请求扫描（wcl-scan-reqs=13，我们只跑了 3 轮），
    // 如果请求也受 10 秒节流，绝大多数请求只能等 20 秒超时
    // （wcl-scan-last-status = kIOReturnTimeout），macOS 于是认为扫描失败、
    // 永不下发关联请求 —— 点选网络"没反应"的根因就在这里。
    // 因此：**系统请求的扫描立刻服务**，节流只作用于自发起/重试。
    const bool requested = ic.ic_wcl_scan_requested;
    if (!requested && scanTickCount < scanNextAllowedTick)
        return;

    // WCL 连接请求 0→1 跳变 = 用户新点了一次网络：重置本代次的重试计数
    {
        const bool req = ic.ic_wcl_join_requested != 0;
        if (req && !joinRequestedPrev) {
            ++joinRequestSeq;
            joinTriggersForSeq = 0;
            IOLog("Ath10kHal: 新的连接请求 #%u\n", joinRequestSeq);
        }
        joinRequestedPrev = req;
    }

    // M1-d 关键修正：macOS 的扫描请求有 20 秒预算，而"排队等当前轮结束 + 再扫一轮"
    // 会轻易超时（真机实测 45 次请求只有 27 次完成、17 次超时）。
    // 若最近 5 秒内刚扫过且已有结果，直接用现有结果收尾，不再重扫。
    // M1d49："最近 5 秒扫过就复用旧结果收尾"只适用于广播扫描。
    // 用户点选网络时 macOS 发的是**定向扫描**（ic_wcl_scan_ssid_length != 0），
    // 这条快路径只会回 SCAN_DONE、不重新发布任何 ScanResult，于是 macOS
    // 判定"找不到该网络"，连密码框都不弹（真机 2026-11-19 23:5x 现象）。
    // iwx/iwm 对定向扫描一定会真正下发扫描命令，这里照做。
    if (ic.ic_wcl_scan_requested && ic.ic_wcl_scan_ssid_length == 0 &&
        ic.ic_nnodes > 0 &&
        lastScanRoundEndTick != 0 &&
        (scanTickCount - lastScanRoundEndTick) <= 5 &&
        ic.ic_state == IEEE80211_S_SCAN) {
        ++fastScanCompletions;
        scanFeedStatus = "fast-scan-complete";
        if (ic.ic_event_handler) {
            ++scanDoneEvents;
            ic.ic_event_handler(&ic, IEEE80211_EVT_SCAN_DONE, &ic.ic_wcl_scan_seq);
        }
        return;
    }

    // 按请求扫描：开机只跑 kScanInitialRounds 轮（证明通路 + 列表有内容），
    // 之后只有系统真的在请求扫描时才开新一轮。
    if (requested) {
        if (!scanBudget.seen) {          // 新的一次系统扫描请求（按代次）
            scanBudget.seen = true;
            scanBudget.rounds = 0;
            // M1d52：**不再清节点**。
            // 真机证据：用户点选 2F 后 `end-scan-no-bss` 反复出现
            // （join-abort-resets=3），而 scan-ssids 里明明有
            //   "2F|d4:84:09:4a:65:e4|11|25"
            // 原因就是 WCL 在连接期间仍在发扫描请求，每次"新请求"都把
            // ic_tree 清空，紧接着的 end_scan 自然选不到 BSS。
            // iwx/iwm 同样从不调用 ieee80211_free_allnodes，节点老化交给
            // net80211 自己处理。
        }
        if (scanBudget.rounds >= kScanMaxRoundsPerReq)
            return;                       // 本次请求已经扫够，等 WCL 清标志
    } else {
        scanBudget.seen = false;
        if (scanRounds >= kScanInitialRounds)
            return;
    }

    queueScanWork();
}

void Ath10kHal::
startScanTimer()
{
    if (scanTimer || !attached)
        return;
    IOWorkLoop *workLoop = getMainWorkLoop();
    if (!workLoop) {
        IOLog("Ath10kHal: scan timer skipped (no workloop)\n");
        return;
    }
    scanTimer = IOTimerEventSource::timerEventSource(this, scanTimerAction);
    if (!scanTimer) {
        IOLog("Ath10kHal: scan timer allocation failed\n");
        return;
    }
    if (workLoop->addEventSource(scanTimer) != kIOReturnSuccess) {
        IOLog("Ath10kHal: scan timer addEventSource failed\n");
        scanTimer->release();
        scanTimer = nullptr;
        return;
    }
    scanTimer->setTimeoutMS(1000);
    IOLog("Ath10kHal: scan poll timer started (1 Hz, request-driven)\n");
}

void Ath10kHal::
stopScanTimer()
{
    if (!scanTimer)
        return;
    scanTimer->cancelTimeout();
    if (scanTimer->getWorkLoop())
        scanTimer->getWorkLoop()->removeEventSource(scanTimer);
    scanTimer->release();
    scanTimer = nullptr;
}

// ---------------------------------------------------------------------------
// M1-d：连接命令链
//
//   AUTH 之前：VDEV_START → PEER_CREATE → PEER_ASSOC
//   RUN  之前：PEER_AUTHORIZE → VDEV_UP
//
// 参数全部取自 net80211 的 ic_bss（end_scan 选好 AP 后它已被填好）。
// 任何一步失败都只记录 + 让 net80211 自己超时回退，**绝不重试**。
// ---------------------------------------------------------------------------
bool Ath10kHal::
buildConnectParams(const char *stage, Ath10k::WmiConnectParams &c)
{
    struct ieee80211_node *ni = ic.ic_bss;
    if (!ni || !ni->ni_chan || ni->ni_chan == IEEE80211_CHAN_ANYC) {
        joinStatus = "join-no-bss";
        joinLastFailStage = "CONNECT_PARAMS";
        joinLastFailReason = "no-bss";
        if (stage) IOLog("Ath10kHal: JOIN %s 缺少 ic_bss\n", stage);
        return false;
    }
    const UInt32 channel = ieee80211_chan2ieee(&ic, ni->ni_chan);
    if (!Ath10k::wmiScanChannelAllowed(channel)) {
        joinStatus = "join-bad-channel";
        joinLastFailStage = "CONNECT_PARAMS";
        joinLastFailReason = "bad-channel";
        IOLog("Ath10kHal: JOIN %s 信道 %u 不在扫描表内\n", stage, channel);
        return false;
    }

    c = Ath10k::WmiConnectParams();
    // M1d80：记录"连接时用的信道"，与目标 BSS 实际被听到的信道对照
    joinTargetChan = channel;
    for (UInt32 i = 0; i < 6; ++i) {
        c.bssid[i] = ni->ni_bssid[i];
        c.localMac[i] = ic.ic_myaddr[i];
    }
    c.ssidLen = ni->ni_esslen <= 32 ? ni->ni_esslen : 32;
    for (UInt32 i = 0; i < c.ssidLen; ++i)
        c.ssid[i] = ni->ni_essid[i];
    c.channel = channel;
    c.centerChannel = channel;
    c.beaconInterval = ni->ni_intval ? ni->ni_intval : 100;
    c.dtimPeriod = ni->ni_dtimperiod ? ni->ni_dtimperiod : 1;
    c.htEnabled = (ni->ni_flags & IEEE80211_NODE_HT) != 0;
    c.vhtEnabled = (ni->ni_flags & IEEE80211_NODE_VHT) != 0;
    c.secure = (ni->ni_rsnprotos != IEEE80211_PROTO_NONE) ||
               (ni->ni_capinfo & IEEE80211_CAPINFO_PRIVACY) != 0;
    c.peerAuthorize = joinPeerAssocAuthorize;
    c.wmmPresent = (ni->ni_flags & IEEE80211_NODE_QOS) != 0;
    c.txPowerHalfDbm = joinTxPowerHalfDbm;
    c.aid = ni->ni_associd & 0x3fffu;
    c.peerCaps = ni->ni_capinfo;
    c.peerHtCaps = ni->ni_htcaps;
    c.peerVhtCaps = ni->ni_vhtcaps;
    c.nss = 1;
    c.width = 20;
    if (ni->ni_flags & IEEE80211_NODE_HT) {
        const UInt8 chw = ni->ni_htop0 & IEEE80211_HTOP0_CHW;
        if (chw && (ic.ic_htcaps & IEEE80211_HTCAP_CBW20_40))
            c.width = 40;
    }

    c.rateCount = 0;
    const UInt32 nr = ni->ni_rates.rs_nrates;
    for (UInt32 i = 0; i < nr && c.rateCount < 16; ++i) {
        const UInt8 r = ni->ni_rates.rs_rates[i] & 0x7f;
        if (r == 0)
            continue;
        c.rates[c.rateCount++] = r;
    }
    if (!c.rateCount) {
        joinStatus = "join-no-rate";
        joinLastFailStage = "CONNECT_PARAMS";
        joinLastFailReason = "no-rate";
        IOLog("Ath10kHal: JOIN %s 没有可用速率\n", stage);
        return false;
    }
    return true;
}

// M1d46：命令名 → 诊断槽位（PEER_ASSOC 的"刷新"与"首次"共用槽位 2）
static UInt32 ath10kJoinCmdSlot(const char *stage)
{
    if (!stage)
        return 0xffffffffu;
    if (strcmp(stage, "VDEV_START") == 0)      return 0;
    if (strcmp(stage, "PEER_CREATE") == 0)     return 1;
    if (strcmp(stage, "PEER_ASSOC") == 0)      return 2;
    if (strcmp(stage, "VDEV_UP") == 0)         return 3;
    if (strcmp(stage, "PEER_AUTHORIZE") == 0)  return 4;
    return 0xffffffffu;
}

// 连接命令序列互斥：拿不到就阻塞等（另一个序列最多几百毫秒）。
// 返回 false 只代表锁不可用（未分配），调用方仍可继续执行——单线程时等价。
bool Ath10kHal::
joinLockAcquire(const char *who)
{
    if (!joinLock) {
        ++joinLockFails;
        joinStatus = "join-lock-unavailable";
        IOLog("Ath10kHal: JOIN blocked (serialization lock unavailable, %s)\n",
              who ? who : "?");
        return false;
    }
    if (!IOLockTryLock(joinLock)) {
        ++joinLockWaits;
        IOLog("Ath10kHal: JOIN 序列等待互斥锁（%s）等待=%u\n",
              who ? who : "?", joinLockWaits);
        IOLockLock(joinLock);            // 可睡眠的互斥，允许串行化长序列
    }
    return true;
}

void Ath10kHal::
joinLockRelease()
{
    if (joinLock)
        IOLockUnlock(joinLock);
}

// cleanupPending is shared by the workloop, CE1 completion pump and join worker.
// Serialize publication and consumption so a completion cannot race the worker's
// clear and lose the only teardown retry request.
void Ath10kHal::
markConnectionCleanupPending()
{
    if (!stateQueueLock)
        return;
    IOSimpleLockLock(stateQueueLock);
    cleanupPending = true;
    IOSimpleLockUnlock(stateQueueLock);
}

bool Ath10kHal::
takeConnectionCleanupPending()
{
    if (!stateQueueLock)
        return false;
    IOSimpleLockLock(stateQueueLock);
    const bool pending = cleanupPending;
    cleanupPending = false;
    IOSimpleLockUnlock(stateQueueLock);
    return pending;
}

// A newly returned WMI credit can make a previously deferred cleanup command
// submit-able. Trigger the existing serialized worker from both CE1 trailer
// credits and CE2 WMI-event credits; never issue teardown in the pump itself.
void Ath10kHal::
retryDeferredConnectionCleanupAfterCredit()
{
    if (shuttingDown || !txQueueLock)
        return;
    IOLockLock(txQueueLock);
    const bool cleanupBlocked = connectionCleanupBlocked;
    IOLockUnlock(txQueueLock);
    if (cleanupBlocked) {
        markConnectionCleanupPending();
        scheduleJoinWork();
    }
}

// Allocate, publish and enter the single ONCE worker under stateQueueLock.
// This closes the race where two producers observed a null handle and created
// independent workers, and it serializes thread_call_enter against detach.
void Ath10kHal::
scheduleJoinWork()
{
    if (!stateQueueLock) {
        joinStatus = "state-queue-lock-unavailable";
        return;
    }

    IOSimpleLockLock(stateQueueLock);
    if (shuttingDown) {
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    if (!joinWorkCall) {
        IOSimpleLockUnlock(stateQueueLock);
        joinStatus = "join-worker-unavailable";
        return;
    }
    if (joinWorkRunning) {
        // Do not queue the same ONCE call while its callback is active: some
        // thread_call implementations may run a second invocation concurrently.
        // The active worker checks this bit under the same lock before exit.
        joinWorkRerunPending = true;
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    thread_call_enter(joinWorkCall);
    IOSimpleLockUnlock(stateQueueLock);
}

// Detach removes the handle under the same lock used by scheduleJoinWork(),
// then waits outside the spin lock for any running callback.
void Ath10kHal::
cancelJoinWork()
{
    thread_call_t call = nullptr;
    if (stateQueueLock) {
        IOSimpleLockLock(stateQueueLock);
        call = joinWorkCall;
        joinWorkCall = nullptr;
        IOSimpleLockUnlock(stateQueueLock);
    } else {
        call = joinWorkCall;
        joinWorkCall = nullptr;
    }
    if (call) {
        thread_call_cancel_wait(call);
        thread_call_free(call);
    }
}

// join-status 会被后续事件覆盖（历史上多次因此丢现场）。
// 1 Hz 采样一次，只要发生变化就记进环形历史。
void Ath10kHal::
noteJoinStatus()
{
    if (!joinStatus)
        return;
    if (joinHistCount > 0) {
        const UInt32 last = (joinHistCount - 1) % kJoinHistSlots;
        if (strcmp(joinHist[last], joinStatus) == 0)
            return;
    }
    char *slot = joinHist[joinHistCount % kJoinHistSlots];
    strlcpy(slot, joinStatus, sizeof(joinHist[0]));
    ++joinHistCount;
}

bool Ath10kHal::
submitConnectCommand(const UInt8 *frame, UInt32 bytes, const char *stage)
{
    if (!wmiTxBuffer.allocated()) {
        joinStatus = "join-no-wmi-buffer";
        return false;
    }
    bcopy(frame, wmiTxBuffer.virtualAddress(), bytes);
    ++joinCommands;
    joinLastCmd = stage;
    joinStateSinceTick = scanTickCount;
    const UInt32 cmdSlot = ath10kJoinCmdSlot(stage);
    if (cmdSlot < kJoinCmdSlots)
        ++joinCmdAttempts[cmdSlot];
    if (!wmiSubmitAndReclaim(bytes, 2000)) {
        if (cmdSlot < kJoinCmdSlots)
            ++joinCmdFails[cmdSlot];
        joinLastCmdOk = false;
        ++joinCommandFails;
        joinStatus = wmiTxFail ? wmiTxFail : "join-submit-failed";
        // 持久记录：joinStatus 会被后续 kick/扫描状态覆盖，这里单独留证
        joinLastFailStage = stage;
        joinLastFailReason = wmiTxFail ? wmiTxFail : "join-submit-failed";
        IOLog("Ath10kHal: JOIN %s 失败 reason=%s (wmiSeq=%u)\n",
              stage, joinLastFailReason, wmiSeq);
        publishScanResultsProperties();
        return false;
    }
    joinLastCmdOk = true;
    IOLog("Ath10kHal: JOIN %s ok bytes=%u seq=%u\n", stage, bytes, wmiSeq);
    publishScanResultsProperties();
    return true;
}

// M1d46：连接命令序列必须串行化。
// 扫描 worker（prepare）与 RX 泵（complete / set-key 触发的授权）在不同线程，
// 共用 wmiTxBuffer + CE3；并发进入会造成命令帧交错、joinStage 撕裂，
// 也是之前固件断言的合理诱因。包装函数保证所有出口都释放锁。
// M1d56：连接前停掉固件扫描（参考实现 Ath10kPCIDevice.cpp 里
// buildWMIStopScan 的用法）。真机 M1d55：认证帧 4 次提交全部失败
// （3 次超时 + 1 次 status=2），而同一帧在 M1d54 扫描空闲时能成功——
// 差别就是发送时固件正在扫描别的信道。
// M1d57：CE4 源描述符是否已被设备消费（currentSrcRead 追上了 httTxNext）。
bool Ath10kHal::
ce4DescriptorConsumed()
{
    if (httTxNext == 0xffffffffu)
        return true;                     // 从未提交过
    UInt32 read = 0xffffffffu;
    const UInt32 base = Ath10k::ceBaseAddress(4);
    if (!regs.read32(base + Ath10k::kCECurrentSrcRead, read))
        return false;
    if (read == 0xdeadbeefu || read == 0xffffffffu)
        return false;
    return (read & (Ath10k::kCEHostConfig[4].srcEntries - 1u)) ==
           (httTxNext & (Ath10k::kCEHostConfig[4].srcEntries - 1u));
}

// M1d65：联调用的自测连接。
//
// 完全照胶水层的做法（AirportItlwm.cpp:158-198 / SkywalkInterface.cpp:111-153）：
//   1) 写 ic_des_essid / ic_des_esslen；
//   2) 填 struct ieee80211_wpaparams，写 ic_psk，置 IEEE80211_F_PSK；
//   3) 调 ieee80211_ioctl_setwpaparms() 打开 RSN。
// 之后 net80211 会在下一次 end_scan 时按 ic_des_essid 选定该 BSS 并进入 AUTH。
//
// 与胶水的唯一差别：这里只开 WPA2 + CCMP（胶水在 #ifndef AIRPORT_WCL
// 分支里把 i_protos 设成 WPA1|WPA2，按 setwpaparms 的规则会把组播套件
// 推成 TKIP）。真机 AP(2F) 是 RSN/CCMP，所以这里明确指定 CCMP。
void Ath10kHal::
applyAutoJoin()
{
    if (autoJoinApplied || !kAutoJoinEnabled)
        return;
    const UInt32 len = static_cast<UInt32>(strlen(kAutoJoinSsid));
    if (!len || len > IEEE80211_NWID_LEN)
        return;
    const bool sameTarget =
        ic.ic_des_esslen == len &&
        memcmp(ic.ic_des_essid, kAutoJoinSsid, len) == 0;
    if (ic.ic_des_esslen != 0 && !sameTarget)
        return;                          // WCL 的目标是别的网络，别抢

    if (!sameTarget) {
        bzero(ic.ic_des_essid, sizeof(ic.ic_des_essid));
        for (UInt32 i = 0; i < len; ++i)
            ic.ic_des_essid[i] = static_cast<UInt8>(kAutoJoinSsid[i]);
        ic.ic_des_esslen = len;
    }

    // M1d66：必须照 WCL.cpp:669-676 的完整动作来，否则 net80211 根本不会选这个 AP。
    // 关键在 ieee80211_node.c:1061 的 AIRPORT_WCL 分支：
    //     if (!ic->ic_wcl_join_requested) return IEEE80211_NODE_ASSOCFAIL_ESSID;
    // 即：**WCL 没置这个标志时，任何 BSS 都会被 match_bss 否决**。
    // 只设 ic_des_essid 是不够的——这正是 M1d65 一直 end-scan-no-bss 的原因。
    if (!sameTarget) {
        ic.ic_wcl_join_requested = true;
        ic.ic_wcl_scan_requested = false;
    }

    // 目标 BSSID：扫描缓存里能找到就锁定（与 WCL 行为一致），找不到就不锁定
    UInt8 targetMac[6];
    bool haveTarget = false;
    for (UInt32 i = 0; i < scanBssCount; ++i) {
        if (scanBss[i].ssidLen != len)
            continue;
        bool same = true;
        for (UInt32 k = 0; k < len; ++k)
            if (scanBss[i].ssid[k] != static_cast<UInt8>(kAutoJoinSsid[k])) {
                same = false;
                break;
            }
        if (!same)
            continue;
        for (UInt32 k = 0; k < 6; ++k)
            targetMac[k] = scanBss[i].mac[k];
        haveTarget = true;
        break;
    }
    if (haveTarget) {
        for (UInt32 k = 0; k < 6; ++k)
            ic.ic_des_bssid[k] = targetMac[k];
        ic.ic_flags |= IEEE80211_F_DESBSSID;
    } else {
        ic.ic_flags &= ~IEEE80211_F_DESBSSID;
    }

    struct ieee80211_wpaparams wpa;
    bzero(&wpa, sizeof(wpa));
    wpa.i_enabled     = 1;
    wpa.i_protos      = IEEE80211_WPA_PROTO_WPA2;
    wpa.i_akms        = IEEE80211_WPA_AKM_PSK;
    wpa.i_groupcipher = IEEE80211_WPA_CIPHER_CCMP;
    wpa.i_ciphers     = IEEE80211_WPA_CIPHER_CCMP;
    // PSK：boot-arg 给了真实口令就用 PBKDF2-SHA1 推导 PMK（IEEE 802.11i H.4），
    // 否则使用 M1d88 的联调默认口令；两者都不可用时才退回占位值。
    bool pskDerived = false;
    // PE_parse_boot_argn 会把纯数字 boot-arg 当整数写入（4 字节），
    // 因此长度不在 8..63 时一律视为无效，回退到写死的联调口令。
    const bool bootPskValid = autoJoinPskLen >= 8 && autoJoinPskLen <= 63;
    const char *psk = bootPskValid ? autoJoinPsk : kAutoJoinPskDefault;
    UInt32 pskLen = autoJoinPskLen;
    if (!bootPskValid) {
        pskLen = 0;
    }
    if (!pskLen && psk) {
        while (psk[pskLen])
            ++pskLen;
    }
    if (pskLen >= 8 && pskLen <= 63) {
        // M1d102：盐必须是固定的目标 SSID 字节。WCL 会改写 ic_des_essid，
        // 用它当 PBKDF2 盐会让 autoJoinPmk 在无感知的情况下变成别的网络的 PMK。
        UInt8 ssidSalt[IEEE80211_NWID_LEN];
        bzero(ssidSalt, sizeof(ssidSalt));
        for (UInt32 i = 0; i < len; ++i)
            ssidSalt[i] = static_cast<UInt8>(kAutoJoinSsid[i]);
        // M1d104：先写本地缓冲，不能回读 ic_psk 再保存。WCL 与我们并发，
        // 派生后、回读前 ic_psk 可能已被改成其他网络的 PMK。
        UInt8 customPmk[IEEE80211_PMK_LEN] = {};
        UInt8 refPmk[IEEE80211_PMK_LEN] = {};
        const bool customOk = Ath10k::deriveWpaPmk(
            psk, ssidSalt, len, customPmk, sizeof(customPmk));
        const bool refOk =
            pbkdf2_sha1(psk, ssidSalt, len, 4096,
                        refPmk, sizeof(refPmk)) == 0;
        const UInt8 *derivedPmk = refOk ? refPmk : (customOk ? customPmk : nullptr);
        if (derivedPmk) {
            pskDerived = true;
            ++autoJoinPskDerived;
            autoJoinPskLen = pskLen;
            bcopy(derivedPmk, autoJoinPmk, sizeof(autoJoinPmk));
            bcopy(derivedPmk, ic.ic_psk, sizeof(ic.ic_psk));
            autoJoinPmkValid = true;
        }
    }
    if (!pskDerived) {
        autoJoinPmkValid = false;
        for (UInt32 i = 0; i < sizeof(ic.ic_psk); ++i)
            ic.ic_psk[i] = static_cast<UInt8>(0x5a + i);
    }
    ic.ic_flags |= IEEE80211_F_PSK;
    ieee80211_ioctl_setwpaparms(&ic, &wpa);
    ic.ic_flags |= IEEE80211_F_RSNON;

    autoJoinApplied = true;
    IOLog("Ath10kHal: AUTO-JOIN ssid=%u.%s（联调自测；%s）\n",
          len, kAutoJoinSsid, pskDerived ? "PMK derived" : "placeholder PSK");
}

bool Ath10kHal::
stopFirmwareScan(const char *stage)
{
    const bool scanActive = scanStarted && !scanCompleted;
    const bool workerRunning = scanWorkRunning;
    if (!scanActive && !scanWorkRunning)
        return true;
    if (!wmiTxBuffer.allocated() || !wmiEndpoint || wmiEndpoint == 0xff)
        return false;

    // M1d105：先让扫描 worker 退出，再由连接 worker 独占 WMI/CE2。
    // 旧实现最多等 300 ms 且失败仍继续，VDEV_START 会与扫描泵并发；
    // 真机表现就是 0x5001 永不回复、CE3 随后停止消费。
    if (workerRunning) {
        ++scanStopWaits;
        scanAbortRequested = true;
        for (UInt32 i = 0; i < 1000 && scanWorkRunning; ++i)
            IOSleep(1);
        if (scanWorkRunning) {
            ++scanStopTimeouts;
            scanAbortRequested = false;
            IOLog("Ath10kHal: STOP_SCAN failed: scan worker still running (%s)\n",
                  stage ? stage : "?");
            return false;
        }
    }

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    bool ok = true;
    if (scanActive || workerRunning) {
        if (!Ath10k::buildWMIStopScan(buf, Ath10k::kWMICommandBufferBytes,
                                      wmiEndpoint, static_cast<UInt8>(wmiSeq))) {
            scanAbortRequested = false;
            IOLog("Ath10kHal: STOP_SCAN build FAILED (%s)\n", stage ? stage : "?");
            return false;
        }
        ++scanStopSends;
        ok = wmiSubmitAndReclaim(32, 300);
        if (ok)
            ++scanStopOk;
        IOLog("Ath10kHal: STOP_SCAN %s (%s) active=%d worker=%d\n",
              ok ? "sent" : "FAILED", stage ? stage : "?",
              (int)scanActive, (int)workerRunning);
    }
    scanAbortRequested = false;
    if (!ok)
        return false;
    scanStarted = false;
    scanCompleted = false;
    return true;
}

bool Ath10kHal::
runJoinPrepare()
{
    if (!joinLockAcquire("prepare"))
        return false;
    joinSequenceActive = true;
    const bool ok = runJoinPrepareLocked();
    joinSequenceActive = false;
    // A failed/new prepare must not reset metadata or the retry image while
    // the previous management frame is still owned by firmware.
    bool canResetTxState = false;
    if (txQueueLock) {
        IOLockLock(txQueueLock);
        canResetTxState = !httTxOwned;
        IOLockUnlock(txQueueLock);
    }
    if (canResetTxState) {
        httTxKind = 0;
        httTxStartAbs = 0;
        mgmtRetryCount = 0;
        mgmtRetryLength = 0;
        bzero(mgmtRetryBuffer, sizeof(mgmtRetryBuffer));
        mgmtTxAsyncRetries = 0;
        mgmtTxTimeouts = 0;
        mgmtTxLastStatus = 0;
        mgmtTxFailReason = "none";
        txWatchdogRecoveries = 0;
        txWatchdogBusy = false;
        txServiceRuns = 0;
        httTxCompletionSeen = 0;
        httTxCompletionMismatch = 0;
    }
    joinLockRelease();
    if (!in80211Input)
        drainDeferredRxFrames();
    return ok;
}

bool Ath10kHal::
runJoinComplete()
{
    // 进入前先判断，避免无意义地抢锁（该判断在 Locked 版本里还有一次）
    if (!joinEnabled || joinStage < 2)
        return false;
    if (joinStage >= 7) {
        ++joinCompleteSkips;
        return true;
    }
    if (!joinLockAcquire("complete"))
        return false;
    joinSequenceActive = true;
    const bool ok = runJoinCompleteLocked();
    joinSequenceActive = false;
    joinLockRelease();
    if (!in80211Input)
        drainDeferredRxFrames();
    return ok;
}

bool Ath10kHal::
installKey(struct ieee80211_node *ni, struct ieee80211_key *k)
{
    if (!joinLockAcquire("set-key"))
        return false;
    joinSequenceActive = true;
    const bool ok = installKeyLocked(ni, k);
    joinSequenceActive = false;
    joinLockRelease();
    if (!in80211Input)
        drainDeferredRxFrames();
    return ok;
}

// M1d53：等 WMI_TLV_VDEV_START_RESP_EVENTID(0x5001)（参考实现的 startReply 门禁）。
// 事件布局：HTC(8) + cmd(4) + TLV tlv(4) + payload；status 在 payload+12。
bool Ath10kHal::
waitForVdevStartReply(UInt32 timeoutMs)
{
    // 注意：**不在这里重置标志**。事件可能在提交命令后的信用回收阶段
    // （wmiSubmitAndReclaim → wmiPumpOnce → CE1）就已经到达。
    // 重置点放在提交命令之前（见 runJoinPrepareLocked）。
    if (vdevStartReplied)
        return vdevStartStatus == 0;
    if (timeoutMs == 0)
        return false;

    UInt64 t0 = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &t0);

    for (;;) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent))
            break;
        // M1d119：标志由当前泵 owner 在 wmiPumpOnceBody 里记账，等待方
        // 只轮询状态，不要求自己就是泵线程。
        if (vdevStartReplied) {
            IOLog("Ath10kHal: VDEV_START_RESP received status=%u events=%u\n",
                  vdevStartStatus, vdevStartReplyEvents);
            return vdevStartStatus == 0;
        }
        UInt64 now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if ((now - t0) / 1000000ULL >= timeoutMs)
            break;
        IOSleep(1);
    }
    IOLog("Ath10kHal: VDEV_START_RESP 超时（%u ms）\n", timeoutMs);
    return false;
}

bool Ath10kHal::
waitForVdevStopReply(UInt32 timeoutMs)
{
    if (!vdevStopIssued || timeoutMs == 0)
        return false;
    if (vdevStopReplied)
        return true;

    UInt64 start = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &start);
    for (;;) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            if (vdevStopReplied)
                return true;
            break;
        }
        if (vdevStopReplied) {
            IOLog("Ath10kHal: VDEV_STOPPED received events=%u\n",
                  vdevStopReplyEvents);
            return true;
        }

        UInt64 now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if ((now - start) / 1000000ULL >= timeoutMs)
            break;
        IOSleep(1);
    }

    IOLog("Ath10kHal: VDEV_STOPPED timed out (%u ms) issued=%d events=%u\n",
          timeoutMs, (int)vdevStopIssued, vdevStopReplyEvents);
    return false;
}

// 直接从 CE1 原始 HTC 包解析 peer-map（BootProbe waitPeerMap 的移植）。
// 布局：f[8]=3, f[9]=vdev, f+10=peer id(u16), f+12..17=peer MAC。
bool Ath10kHal::
pumpCE1PeerMapRaw(bool &gotPacket)
{
    static constexpr UInt32 kRxCE = Ath10k::kBMICENumToHost;
    gotPacket = false;
    const UInt32 entries = Ath10k::kCEHostConfig[kRxCE].dstEntries;
    if (!cePipesProgrammed || entries == 0 || !htcCtrlRxBuffer.allocated() ||
        !ceDstRings[kRxCE].allocated())
        return true;
    if (!htcEnsureRuntimeRx())
        return false;

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceDstRings[kRxCE].virtualAddress());
    if (!ceDstRings[kRxCE].syncFromDevice())
        return false;
    auto *desc = &ring[runtimeRxSlot];
    const UInt32 bytes = desc->nbytes;
    if (!bytes)
        return true;
    if (desc->address != static_cast<UInt32>(htcCtrlRxBuffer.dmaAddress()) ||
        bytes > htcCtrlRxBuffer.length())
        return false;
    if (!htcCtrlRxBuffer.syncFromDevice())
        return false;

    const auto *f = reinterpret_cast<const UInt8 *>(htcCtrlRxBuffer.virtualAddress());
    gotPacket = true;

    // Apply the same transactional HTC-credit validation as the normal CE1
    // runtime path. A malformed trailer invalidates this frame and must not
    // allow a PEER_MAP/UNMAP transition to be committed from it.
    bool applied = false;
    const char *creditError =
        Ath10k::applyHTCCreditTrailer(f, bytes, wmiCredits, applied);
    if (!creditError) {
        if (bytes >= 20 && f[8] == 0x03)
            handlePeerMapMessage(f, bytes);
        else if (bytes >= 12 && f[8] == 0x04)
            handlePeerUnmapMessage(f, bytes);
    }

    // Always consume/repost the CE RX descriptor before reporting a trailer
    // error; otherwise one malformed credit record would strand this slot.
    const bool reposted = htcRuntimeRepostRx();
    if (creditError) {
        wmiParseError = creditError;
        wmiEventStatus = "ce1-credit-invalid";
        IOLog("Ath10kHal: raw CE1 trailer INVALID reason=%s bytes=%u\n",
              creditError, bytes);
        return false;
    }
    if (applied && reposted) {
        ++ce1CreditApplied;
        retryDeferredConnectionCleanupAfterCredit();
    }
    return reposted;
}


void Ath10kHal::
handlePeerMapMessage(const UInt8 *f, UInt32 bytes)
{
    if (!f || bytes < 20 || f[8] != 0x03) return;
    if (!txQueueLock) { joinStatus = "tx-queue-lock-unavailable"; return; }
    const UInt8 vdev = f[9];
    const UInt16 id = Ath10k::htcReadLE16(f + 10);
    const UInt8 *mac = f + 12;
    bool duringDelete = false;
    UInt32 mapCount = 0;
    Ath10k::PeerMapInsertResult result = Ath10k::PeerMapInsertResult::Poisoned;
    IOLockLock(txQueueLock);
    result = peerMapTracker.map(id, vdev, mac);
    if (result == Ath10k::PeerMapInsertResult::Added ||
        result == Ath10k::PeerMapInsertResult::Duplicate) {
        peerVdevId = vdev;
        peerId = id;
        bcopy(mac, peerMapMac, sizeof(peerMapMac));
        peerMapMacValid = true;
        peerMapped = true;
        ++httPeerMapCount;
        UInt32 slot = 4;
        for (UInt32 i = 0; i < peerCacheUsed && i < 4; ++i)
            if (peerCacheVdev[i] == vdev && bcmp(peerCacheMac[i], mac, 6) == 0) {
                slot = i; break;
            }
        if (slot == 4 && peerCacheUsed < 4) slot = peerCacheUsed++;
        if (slot < 4) {
            bcopy(mac, peerCacheMac[slot], 6);
            peerCacheId[slot] = id;
            peerCacheVdev[slot] = vdev;
        }
        duringDelete = peerDeleteAwaitingUnmap &&
            (peerDeleteVdevId == 0xff || peerDeleteVdevId == vdev) &&
            bcmp(peerDeleteMac, mac, 6) == 0;
        mapCount = httPeerMapCount;
    } else {
        ++httPeerMapRejected;
    }
    IOLockUnlock(txQueueLock);
    if (result == Ath10k::PeerMapInsertResult::Added ||
        result == Ath10k::PeerMapInsertResult::Duplicate)
        IOLog("Ath10kHal: HTT PEER_MAP vdev=%u peer=%u (#%u)%s\n",
              vdev, id, mapCount, duringDelete ? " during-delete" : "");
    else {
        joinStatus = "htt-peer-map-tracker-poisoned";
        IOLog("Ath10kHal: HTT PEER_MAP rejected vdev=%u peer=%u result=%u\n",
              vdev, id, static_cast<UInt32>(result));
    }
}

void Ath10kHal::
handlePeerUnmapMessage(const UInt8 *f, UInt32 bytes)
{
    if (!f || bytes < 12 || f[8] != 0x04) return;
    if (!txQueueLock) { joinStatus = "tx-queue-lock-unavailable"; return; }
    const UInt16 id = Ath10k::htcReadLE16(f + 10);
    Ath10k::PeerMapRecord removed{};
    Ath10k::PeerMapRemoveResult result = Ath10k::PeerMapRemoveResult::Poisoned;
    bool retryCleanup = false;
    UInt32 remaining = 0;
    IOLockLock(txQueueLock);
    result = peerMapTracker.unmap(id, &removed);
    if (result == Ath10k::PeerMapRemoveResult::Removed) {
        ++httPeerUnmapCount;
        if (peerId == id && peerMapMacValid &&
            bcmp(peerMapMac, removed.mac, sizeof(peerMapMac)) == 0 &&
            peerVdevId == removed.vdevId) {
            UInt16 replacementId = 0xffff;
            UInt8 replacementVdev = 0xff;
            if (peerMapTracker.findByMac(removed.mac, removed.vdevId,
                                         replacementId, replacementVdev)) {
                peerId = replacementId;
                peerVdevId = replacementVdev;
                peerMapped = true;
            } else {
                peerMapped = false;
                peerId = 0xffff;
                peerVdevId = 0xff;
                peerMapMacValid = false;
                bzero(peerMapMac, sizeof(peerMapMac));
            }
        }
        for (UInt32 i = 0; i < peerCacheUsed && i < 4; ) {
            if (peerCacheId[i] == id && peerCacheVdev[i] == removed.vdevId &&
                bcmp(peerCacheMac[i], removed.mac, 6) == 0) {
                for (UInt32 j = i + 1; j < peerCacheUsed && j < 4; ++j) {
                    bcopy(peerCacheMac[j], peerCacheMac[j - 1], 6);
                    peerCacheId[j - 1] = peerCacheId[j];
                    peerCacheVdev[j - 1] = peerCacheVdev[j];
                }
                --peerCacheUsed;
                bzero(peerCacheMac[peerCacheUsed], 6);
                peerCacheId[peerCacheUsed] = 0;
                peerCacheVdev[peerCacheUsed] = 0;
                continue;
            }
            ++i;
        }
        retryCleanup = peerDeleteAwaitingUnmap &&
            (peerDeleteVdevId == 0xff || peerDeleteVdevId == removed.vdevId) &&
            bcmp(peerDeleteMac, removed.mac, 6) == 0 &&
            !peerMapTracker.hasMac(peerDeleteMac, peerDeleteVdevId);
    } else if (result == Ath10k::PeerMapRemoveResult::Unknown) {
        ++httPeerUnmapUnknown;
    } else {
        ++httPeerMapRejected;
    }
    remaining = peerMapTracker.mappedCount();
    IOLockUnlock(txQueueLock);
    if (result == Ath10k::PeerMapRemoveResult::Removed)
        IOLog("Ath10kHal: HTT PEER_UNMAP peer=%u vdev=%u remaining=%u\n",
              id, removed.vdevId, remaining);
    else
        IOLog("Ath10kHal: HTT PEER_UNMAP peer=%u result=%u\n",
              id, static_cast<UInt32>(result));
    if (retryCleanup && !shuttingDown) {
        markConnectionCleanupPending();
        scheduleJoinWork();
    }
}

bool Ath10kHal::
waitForPeerUnmapReply(const UInt8 *mac, UInt8 vdevId, UInt32 timeoutMs)
{
    if (!mac || !txQueueLock) return false;
    IOLockLock(txQueueLock);
    ++peerUnmapWaits;
    IOLockUnlock(txQueueLock);
    UInt64 start = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &start);
    for (;;) {
        IOLockLock(txQueueLock);
        const bool poisoned = peerMapTracker.poisoned();
        IOLockUnlock(txQueueLock);
        if (poisoned) { joinStatus = "peer-map-tracker-poisoned"; return false; }
        if (shuttingDown) return false;

        // PEER_MAP can already be queued behind the normal CE1 two-packet
        // budget while the software tracker is still empty. Do not accept an
        // empty snapshot until this owned pass observed CE1 queue exhaustion.
        // Unrelated RX/TX traffic in a drained pass must not block teardown.
        bool gotEvent = false;
        bool pumpBusy = false;
        bool ce1BudgetExhausted = false;
        if (!wmiPumpOnce(gotEvent, &pumpBusy, &ce1BudgetExhausted)) {
            joinStatus = "peer-unmap-pump-failed";
            return false;
        }
        if (!pumpBusy && !ce1BudgetExhausted) {
            IOLockLock(txQueueLock);
            const bool stillMappedAfterDrain = peerMapTracker.hasMac(mac, vdevId);
            IOLockUnlock(txQueueLock);
            if (Ath10k::peerDeleteCanComplete(stillMappedAfterDrain,
                                              pumpBusy, ce1BudgetExhausted))
                return true;
        }
        UInt64 now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if ((now - start) / 1000000ULL >= timeoutMs) {
            IOLockLock(txQueueLock);
            ++peerUnmapTimeouts;
            IOLockUnlock(txQueueLock);
            joinStatus = "peer-delete-unmap-timeout";
            IOLog("Ath10kHal: PEER_DELETE waiting for PEER_UNMAP timed out (%u ms)\n",
                  timeoutMs);
            return false;
        }
        IOSleep(1);
    }
}

// M1d53：等 HTT type 3（peer map）。布局：f[8]=3, f[9]=vdev, f+10=peer id(u16),
// f+12..17=peer MAC，整条 20 字节（参考实现同样按 20 校验）。
bool Ath10kHal::
waitForPeerMapReply(UInt32 timeoutMs)
{
    // 同上：peer map 是一次性事件，很可能在 PEER_CREATE 的信用回收阶段
    // 就已经到达。这里只等待标志变真，绝不重置（M1d53 就是因为在这里
    // 重置，导致 peer-mapped 恒为 0）。
    if (peerMapped)
        return true;
    if (timeoutMs == 0)
        return false;

    UInt64 t0 = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &t0);
    for (;;) {
        // BootProbe 路径：直接读 CE1 的原始 HTC 包并解析 HTT peer-map，
        // 不依赖参考实现的 wmiPumpOnce/htcRuntimePump 分发。
        // 仍用 wmiPumpEnter/Exit 与 RX 线程串行化，避免重复消费。
        if (!wmiPumpEnter()) {
            ++wmiPumpBusySkips;
        } else {
            bool gotPacket = false;
            const bool ok = pumpCE1PeerMapRaw(gotPacket);
            wmiPumpExit();
            if (!ok)
                break;
        }
        if (peerMapped)
            return true;
        UInt64 now = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now);
        if ((now - t0) / 1000000ULL >= timeoutMs)
            break;
        IOSleep(1);
    }
    IOLog("Ath10kHal: PEER_MAP 超时（%u ms）\n", timeoutMs);
    return false;
}

// M1d60：把本端的 RSN 套件校正成与 AP 相容。
//
// 真机 M1d59 的 RSN IE 对比：
//   AP   : group=CCMP, pairwise={CCMP,TKIP}, AKM=PSK
//   我们 : group=TKIP, pairwise={TKIP}
// net80211 的 ieee80211_choose_rsnparams() 只在 ic_rsnciphers 含 CCMP 时才选 CCMP，
// 否则无条件退化为 TKIP；而 ic_rsnciphers/ic_rsngroupcipher 是被 WCL 的
// SIOCS80211WPA 配成 TKIP 的。组播套件与 AP 不一致时，AP 会静默丢弃关联请求
// （正常应回 status 19），表现正是"帧已 ACK、AP 零响应"。
bool Ath10kHal::
applyApRsnCiphers()
{
    if (!(ic.ic_flags & IEEE80211_F_RSNON))
        return false;
    UInt32 group = 0;                       // 00 0f ac XX 里的 XX
    UInt32 pairwise = 0;                    // 位掩码：bit1=TKIP(4)，bit2=CCMP(8)
    UInt32 apCaps = 0;                      // AP RSN IE 的 RSN Capabilities
    bool capsSeen = false;
    // M1d89：优先用扫描缓存里目标 BSSID 的 RSN IE；若缓存已被新一轮扫描
    // 清空，则退回 net80211 节点上保存的 ni_rsnie_tlv（同样含 tag/len）。
    // 真机 M1d88 的 ap-rsn-ie 可能回退成邻居 AP 的 IE，导致 PMF 误判为 0。
    const UInt8 *ie = nullptr;
    UInt32 len = 0;
    if (ic.ic_bss) {
        for (UInt32 i = 0; i < scanBssCount; ++i) {
            if (!scanBss[i].rsnLen)
                continue;
            if (bcmp(scanBss[i].mac, ic.ic_bss->ni_bssid, 6) != 0)
                continue;
            ie = scanBss[i].rsn;
            len = scanBss[i].rsnLen;
            break;
        }
        if (!ie && ic.ic_bss->ni_rsnie_tlv && ic.ic_bss->ni_rsnie_tlv_len >= 8) {
            ie = ic.ic_bss->ni_rsnie_tlv;
            len = ic.ic_bss->ni_rsnie_tlv_len;
        }
    }
    targetRsnLen = len;
    if (ie && len >= 8) {
        group = ie[7];                      // id(1)+len(1)+ver(2)+OUI(3) → selector
        const UInt32 count = ie[8] | (ie[9] << 8);
        for (UInt32 k = 0; k < count && 10 + k * 4 + 3 < len; ++k) {
            const UInt8 sel = ie[10 + k * 4 + 3];
            if (sel == 2)
                pairwise |= IEEE80211_CIPHER_TKIP;
            else if (sel == 4)
                pairwise |= IEEE80211_CIPHER_CCMP;
        }
        // M1d83：继续往后解析到 RSN Capabilities，拿 AP 的 PMF 要求。
        //   10 + 4*count       = AKM Suite List Count
        //   + 2 + 4*akmCount   = RSN Capabilities
        UInt32 p = 10 + 4 * count;
        if (p + 2 <= len) {
            const UInt32 akmCount = ie[p] | (ie[p + 1] << 8);
            p += 2 + 4 * akmCount;
            if (p + 2 <= len) {
                apCaps = ie[p] | (ie[p + 1] << 8);
                capsSeen = true;
            }
        }
    }
    targetRsnGroup = group;
    targetRsnPairwise = pairwise;
    targetRsnCaps = capsSeen ? apCaps : 0;
    if (capsSeen)
        pmfApCaps = apCaps;
    if (!group || !pairwise) {
        // 没有 RSN IE（开放网络）：清掉可能残留的 PMF 位，避免开机第一次
        // 连过要求 PMF 的 AP 之后，后面的开放网络也带着 MFPR 出去。
        if (pmfRequested) {
            ic.ic_flags &= ~IEEE80211_F_MFPR;
            pmfRequested = false;
        }
        return false;
    }

    const UInt32 wantGroup = (group == 4) ? IEEE80211_CIPHER_CCMP
                          : (group == 2) ? IEEE80211_CIPHER_TKIP : 0;
    // 单播优先 CCMP（AP 同时支持时），否则用 AP 支持的那一个
    const UInt32 wantPair = (pairwise & IEEE80211_CIPHER_CCMP)
                                ? IEEE80211_CIPHER_CCMP
                                : IEEE80211_CIPHER_TKIP;
    if (!wantGroup)
        return false;

    ic.ic_rsngroupcipher = static_cast<enum ieee80211_cipher>(wantGroup);
    ic.ic_rsnciphers = wantPair;
    ic.ic_bss->ni_rsngroupcipher = static_cast<enum ieee80211_cipher>(wantGroup);
    ic.ic_bss->ni_rsnciphers = wantPair;
    ic.ic_bss->ni_rsncipher = static_cast<enum ieee80211_cipher>(wantPair);
    rsnChosenGroup = static_cast<UInt8>(wantGroup);
    ++rsnFixups;

    // M1d83：把 AP 的 PMF 要求落到 net80211 的策略位。
    //
    // 参考（net80211 自身）：
    //   ieee80211_output.c:1080-1094 —— 关联请求里
    //       MFPC 来自 ic_caps & IEEE80211_C_MFP
    //       MFPR 来自 ic_flags & IEEE80211_F_MFPR
    //       并且只有置了 C_MFP 才会追加 Group Integrity Cipher Suite（BIP）
    //   ieee80211_node.c:1001-1010 —— net80211 自己只按本地配置设置这两位上，
    //   从不读取 AP 的 RSN Caps。
    //
    // 真机 M1d82：目标 AP（2F, d4:84:09:4a:65:e4）的 RSN caps=0x0080（MFPR=1），
    // 并带 BIP-CMAC-128；我们发出的关联请求 caps=0x0000、没有 BIP，
    // AP 直接不回关联响应（认证正常、关联静默）。这正是缺这一补丁的表现。
    if (capsSeen &&
        (apCaps & (IEEE80211_RSNCAP_MFPC | IEEE80211_RSNCAP_MFPR))) {
        ic.ic_caps |= IEEE80211_C_MFP;
        ic.ic_rsngroupmgmtcipher = IEEE80211_CIPHER_BIP;
        if (apCaps & IEEE80211_RSNCAP_MFPR) {
            ic.ic_flags |= IEEE80211_F_MFPR;
            pmfRequested = true;
        }
        pmfApCaps = apCaps;
        ++pmfFixups;
        IOLog("Ath10kHal: AP 要求 PMF caps=0x%04x → MFPC%s%s\n",
              apCaps, (apCaps & IEEE80211_RSNCAP_MFPR) ? "+MFPR" : "",
              " +BIP");
    } else if (pmfRequested) {
        ic.ic_flags &= ~IEEE80211_F_MFPR;
        pmfRequested = false;
        pmfApCaps = apCaps;
    }

    IOLog("Ath10kHal: RSN 套件校正 group=%u pairwise=%u（原 ic_rsnciphers 与 AP 不符）\n",
          wantGroup, wantPair);
    return true;
}

// 参考 Ath10kMac 的 DisconnectStage：每次新连接前把上一轮的
// PEER/VDEV 显式删掉，不能只清本地变量。QCA 固件在 PEER_DELETE 之前
// 会保留旧 peer，后续 PEER_CREATE 不再回 peer-map，表现为
// "第二次点击永远 peer-not-mapped" 或 reason 6 deauth。
bool Ath10kHal::
cleanupPreviousConnection()
{
    // TX completion is the ownership boundary for the per-slot payload,
    // fragment and command DMA buffers. VDEV/peer teardown alone does not
    // authorize the host to erase an outstanding HTT TX slot.
    if (!txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        return false;
    }
    IOLockLock(txQueueLock);
    if (connectionCleanupActive) {
        IOLockUnlock(txQueueLock);
        joinStatus = "connection-cleanup-already-active";
        return false;
    }
    bool dataTxStillOwned = false;
    for (UInt32 i = 0; i < kDataTxSlots; ++i)
        dataTxStillOwned = dataTxStillOwned || dataTxSlots[i].owned;
    const bool managementTxStillOwned = httTxOwned;
    const bool peerDeleteAwaiting = peerDeleteAwaitingUnmap;
    UInt8 cleanupBssid[6] = {};
    UInt8 cleanupPeerVdev = 0xff;
    if (peerDeleteAwaiting) {
        bcopy(peerDeleteMac, cleanupBssid, sizeof(cleanupBssid));
        cleanupPeerVdev = peerDeleteVdevId;
    } else if (peerMapMacValid) {
        bcopy(peerMapMac, cleanupBssid, sizeof(cleanupBssid));
        cleanupPeerVdev = peerVdevId;
    } else if (peerCacheUsed) {
        bcopy(peerCacheMac[0], cleanupBssid, sizeof(cleanupBssid));
        cleanupPeerVdev = peerCacheVdev[0];
    } else if (ic.ic_bss) {
        bcopy(ic.ic_bss->ni_bssid, cleanupBssid, sizeof(cleanupBssid));
    }
    const bool trackedPeerForCleanup =
        peerMapTracker.hasMac(cleanupBssid, cleanupPeerVdev);
    if (managementTxStillOwned || dataTxStillOwned) {
        // Any outstanding HTT DMA must complete before firmware peer/VDEV
        // teardown. Keep TX gated; the matching completion callback retries
        // cleanup after releasing the final slot.
        connectionCleanupBlocked = true;
        IOLockUnlock(txQueueLock);
        if (managementTxStillOwned) {
            joinStatus = "mgmt-tx-dma-still-owned";
            IOLog("Ath10kHal: connection cleanup deferred; management HTT TX still owns DMA\n");
        } else {
            joinStatus = "data-tx-dma-still-owned";
            IOLog("Ath10kHal: connection cleanup deferred; data HTT TX still owns DMA\n");
        }
        return false;
    }
    // Close the submit gate atomically with the ownership check. TX service
    // and its final submit boundaries use this same lock, so no new HTT TX can
    // race VDEV_DOWN/PEER_DELETE/VDEV_STOP after this point.
    connectionCleanupActive = true;
    connectionCleanupBlocked = true;
    IOLockUnlock(txQueueLock);

    auto finishCleanup = [this](bool result) {
        if (txQueueLock) {
            IOLockLock(txQueueLock);
            connectionCleanupActive = false;
            if (result)
                connectionCleanupBlocked = false;
            IOLockUnlock(txQueueLock);
        }
        return result;
    };
    if (!vdevStartIssued && !vdevStarted && !vdevStopIssued &&
        !peerCreateIssued && !peerCreated && !peerCacheUsed && !peerMapped &&
        !peerDeleteAwaiting && !trackedPeerForCleanup && !dataTxStillOwned)
        return finishCleanup(true);
    if (!wmiTxBuffer.allocated() || !wmiEndpoint || wmiEndpoint == 0xff)
        return finishCleanup(false);

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    UInt8 bssid[6] = {};
    bcopy(cleanupBssid, bssid, sizeof(bssid));
    const UInt8 bssidVdev = cleanupPeerVdev;

    bool ok = true;
    // 参考 Ath10kMac 顺序：VDEV_DOWN → PEER_DELETE → VDEV_STOP。
    if ((vdevStarted || vdevStartIssued) && !vdevDownDone) {
        if (Ath10k::buildWmiVdevDown(buf, Ath10k::kWMICommandBufferBytes,
                                     wmiEndpoint, static_cast<UInt8>(wmiSeq)) &&
            submitConnectCommand(buf, 20, "VDEV_DOWN")) {
            vdevStartIssued = false;
            vdevDownDone = true;
            IOLog("Ath10kHal: VDEV_DOWN ok\n");
        } else {
            IOLog("Ath10kHal: VDEV_DOWN failed; stop ordered teardown\n");
            return finishCleanup(false);
        }
    }

    // WMI transport completion only proves PEER_DELETE was submitted.
    // Keep the TX gate closed until firmware removes the matching HTT peer map.
    if (peerDeleteAwaiting) {
        if (!waitForPeerUnmapReply(bssid, bssidVdev, 5000))
            return finishCleanup(false);
        IOLockLock(txQueueLock);
        if (peerDeleteAwaitingUnmap &&
            bcmp(peerDeleteMac, bssid, sizeof(peerDeleteMac)) == 0 &&
            peerDeleteVdevId == bssidVdev) {
            peerDeleteAwaitingUnmap = false;
            bzero(peerDeleteMac, sizeof(peerDeleteMac));
            peerDeleteVdevId = 0xff;
        }
        IOLockUnlock(txQueueLock);
    } else if (peerCreated || peerCreateIssued || peerMapped ||
               peerCacheUsed || trackedPeerForCleanup) {
        if (!Ath10k::buildWmiPeerDelete(buf, Ath10k::kWMICommandBufferBytes,
                                        wmiEndpoint, static_cast<UInt8>(wmiSeq), bssid) ||
            !submitConnectCommand(buf, 28, "PEER_DELETE")) {
            IOLog("Ath10kHal: PEER_DELETE submit failed; retain peer state\n");
            return finishCleanup(false);
        }
        IOLockLock(txQueueLock);
        peerDeleteAwaitingUnmap = true;
        bcopy(bssid, peerDeleteMac, sizeof(peerDeleteMac));
        peerDeleteVdevId = bssidVdev;
        peerCreated = false;
        peerCreateIssued = false;
        peerMapped = false;
        peerId = 0xffff;
        peerVdevId = 0xff;
        peerMapMacValid = false;
        peerCacheUsed = 0;
        IOLockUnlock(txQueueLock);

        IOLog("Ath10kHal: PEER_DELETE submitted bssid=%s; awaiting PEER_UNMAP\n",
              ether_sprintf(bssid));
        if (!waitForPeerUnmapReply(bssid, bssidVdev, 5000))
            return finishCleanup(false);
        IOLockLock(txQueueLock);
        if (peerDeleteAwaitingUnmap &&
            bcmp(peerDeleteMac, bssid, sizeof(peerDeleteMac)) == 0 &&
            peerDeleteVdevId == bssidVdev) {
            peerDeleteAwaitingUnmap = false;
            bzero(peerDeleteMac, sizeof(peerDeleteMac));
            peerDeleteVdevId = 0xff;
        }
        IOLockUnlock(txQueueLock);
    }
    if (vdevStarted || vdevStartIssued || vdevStopIssued) {
        if (!vdevStopIssued) {
            // Reset the reply latch before submitting: the stopped event may
            // arrive while submitConnectCommand is pumping CE2 credits.
            vdevStopReplied = false;
            vdevStopReplyEvents = 0;
            if (!Ath10k::buildWmiVdevStop(buf, Ath10k::kWMICommandBufferBytes,
                                         wmiEndpoint, static_cast<UInt8>(wmiSeq)) ||
                !submitConnectCommand(buf, 20, "VDEV_STOP")) {
                IOLog("Ath10kHal: VDEV_STOP submit failed; retain vdev state\n");
                return finishCleanup(false);
            }
            vdevStopIssued = true;
            IOLog("Ath10kHal: VDEV_STOP submitted; awaiting 0x5002 VDEV_STOPPED\n");
        }

        // Transport submission is not firmware completion. Keep the vdev
        // state and TX gate until the matching asynchronous WMI event arrives.
        if (!waitForVdevStopReply(5000)) {
            joinStatus = "join-vdev-stop-no-reply";
            return finishCleanup(false);
        }
        vdevStopIssued = false;
        vdevStarted = false;
        vdevStartIssued = false;
        vdevDownDone = false;
        IOLog("Ath10kHal: VDEV_STOP confirmed events=%u\n", vdevStopReplyEvents);
    }
    {
        IOLockLock(txQueueLock);
        dataTxStillOwned = false;
        for (UInt32 i = 0; i < kDataTxSlots; ++i)
            dataTxStillOwned = dataTxStillOwned || dataTxSlots[i].owned;
        const bool managementTxStillOwnedAfterTeardown = httTxOwned;
        if (dataTxStillOwned || managementTxStillOwnedAfterTeardown) {
            ok = false;
            if (managementTxStillOwnedAfterTeardown) {
                joinStatus = "mgmt-tx-dma-still-owned";
                IOLog("Ath10kHal: VDEV teardown complete but management HTT TX completion is pending; retain TX state and DMA\n");
            } else {
                joinStatus = "data-tx-dma-still-owned";
                IOLog("Ath10kHal: VDEV teardown complete but HTT TX completion is pending; retain DMA slots\n");
            }
        } else {
            joinStage = 0;
            for (UInt32 i = 0; i < kDataTxSlots; ++i)
                dataTxSlots[i] = DataTxSlot{};
            dataTxPending = 0;
            dataTxStallLogged = false;
            dataTxRecoveryRequested = false;
        }
        IOLockUnlock(txQueueLock);
    }
    if (!ok)
        return finishCleanup(false);
    // 每连接状态必须复位，不能只用 attach 时的初值；否则第二次连接
    // 会在新 PTK 前就置 0x42、跳过 PEER_AUTHORIZE(1)、EAPOL 优先失效。
    portAuthorized = false;
    keyPairInstalled = 0;
    keyGroupInstalled = 0;
    negotiatedWmmValid = false;
    dataSkipHead = dataSkipTail = dataSkipCount = 0;
    rxDeferHead = rxDeferTail = rxDeferCount = 0;
    return finishCleanup(ok);
}

bool Ath10kHal::
runJoinPrepareLocked()
{
    if (!joinEnabled)
        return false;
    if (txQueueLock) {
        IOLockLock(txQueueLock);
        const bool cleanupBlocked = connectionCleanupBlocked;
        IOLockUnlock(txQueueLock);
        if (cleanupBlocked) {
            joinStatus = "join-connection-cleanup-pending";
            return false;
        }
    }
    if (joinStage >= 3)          // 已经准备过
        return true;
    // Do not start a new VDEV/peer lifecycle while an earlier management TX
    // still owns the shared HTT command/payload buffers.
    if (!txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        return false;
    }
    IOLockLock(txQueueLock);
    const bool managementTxStillOwned = httTxOwned;
    IOLockUnlock(txQueueLock);
    if (managementTxStillOwned) {
        joinStatus = "join-mgmt-tx-pending";
        return false;
    }
    if (joinStage == 0) {
        // 参考实现：新连接前先删除上一轮 peer/vdev，避免残留状态。
        if (vdevStartIssued || vdevStarted || vdevStopIssued ||
            peerCreateIssued || peerCreated || peerCacheUsed || peerMapped ||
            peerDeleteAwaitingUnmap || dataTxPending > 0) {
            if (!cleanupPreviousConnection()) {
                IOLog("Ath10kHal: 上一轮 PEER/VDEV 或 TX DMA 清理未完成，取消新连接准备\n");
                return false;
            }
        }
        // 新的连接尝试：只重置“关联重试”状态，不清上一轮的取证。
        assocTxCount = 0;
        assocRespSeen = false;
        assocRetryWanted = false;
        assocOriginalLength = 0;
    }
    Ath10k::WmiConnectParams c;
    if (!buildConnectParams("prepare", c))
        return false;

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());

    // M1d56：先把固件扫描停下来，否则后续 VDEV_START / 认证帧会在扫描信道时发出
    if (!stopFirmwareScan("prepare")) {
        joinStatus = "join-scan-stop-failed";
        joinLastFailStage = "STOP_SCAN";
        joinLastFailReason = "scan-not-stopped";
        IOLog("Ath10kHal: 停扫描失败，取消本次连接准备\n");
        return false;
    }

    if (!Ath10k::buildWMIVdevStart(buf, Ath10k::kWMICommandBufferBytes,
                                   wmiEndpoint, static_cast<UInt8>(wmiSeq), c)) {
        joinStatus = "join-build-vdev-start";
        return false;
    }
    vdevStartIssued = true;
    vdevDownDone = false;
    vdevStartReplied = false;
    vdevStartStatus = 0xffffffffu;
    vdevStartReplyEvents = 0;
    vdevStopIssued = false;
    vdevStopReplied = false;
    vdevStopReplyEvents = 0;
    lastVdevStartChannel = c.channel;
    lastVdevStartFreq = Ath10k::connectFreq(c.channel);
    lastVdevStartPhyMode = Ath10k::connectPhyMode(c.channel, c.htEnabled,
                                                  c.vhtEnabled, c.width);
    if (!submitConnectCommand(buf, Ath10k::kWmiVdevStartBytes, "VDEV_START"))
        return false;
    // M1d53：必须等 vdev 真正 start（参考实现 LinkStage::Start 的 startReply 门禁）
    if (!waitForVdevStartReply(500)) {
        joinLastFailStage = "VDEV_START(reply)";
        joinLastFailReason = vdevStartReplied ? "status-nonzero" : "no-reply";
        joinStatus = "join-vdev-start-no-reply";
        IOLog("Ath10kHal: VDEV_START 未确认 replied=%d status=%u\n",
              (int)vdevStartReplied, vdevStartStatus);
        return false;
    }
    joinStage = 1;
    vdevStarted = true;

    // 同一个 BSSID 的 peer 一旦映射成功，固件不会因为再次 PEER_CREATE
    // 而重发 peer-map；连接回退 SCAN 后必须复用，否则第二次点击永远
    // 卡在 peer-not-mapped（真机 2026-11-29 验证）。
    // 多 BSSID 缓存查找（切换 AP 时仍能复用各自的 peer id）。
    bool reusePeer = false;
    for (UInt32 i = 0; i < peerCacheUsed && i < 4; ++i) {
        if (bcmp(peerCacheMac[i], c.bssid, 6) == 0) {
            peerId = peerCacheId[i];
            peerVdevId = peerCacheVdev[i];
            peerMapped = true;
            bcopy(c.bssid, peerMapMac, 6);
            peerMapMacValid = true;
            reusePeer = true;
            break;
        }
    }
    if (reusePeer) {
        ++peerReused;
        joinStatus = "peer-reused";
        IOLog("Ath10kHal: 复用已映射 peer id=%u\n", peerId);
    } else {
        if (!Ath10k::buildWMIPeerCreate(buf, Ath10k::kWMICommandBufferBytes,
                                        wmiEndpoint, static_cast<UInt8>(wmiSeq), c.bssid)) {
            joinStatus = "join-build-peer";
            return false;
        }
        peerMapped = false;
        peerId = 0xffff;
        peerVdevId = 0xff;
        peerMapMacValid = false;
        peerCreateIssued = true;
        if (!submitConnectCommand(buf, Ath10k::kWmiPeerCreateBytes, "PEER_CREATE"))
            return false;
        peerCreated = true;
        if (!waitForPeerMapReply(5000)) {
            joinLastFailStage = "PEER_CREATE(map)";
            joinLastFailReason = "peer-not-mapped";
            joinStatus = "join-peer-not-mapped";
            IOLog("Ath10kHal: PEER_CREATE 未映射\n");
            return false;
        }
    }
    joinStage = 2;

    // PEER_ASSOC 在这里下发一次，收到关联响应后（runJoinComplete）再刷新一次。
    // 两次都必要：
    //   - 只在认证前发：AP 参数还是扫描阶段的估计值，不够准；
    //   - 只在关联后发：固件在发认证/关联帧时还没有该 peer 的速率集合，
    //     真机 M1d37 因此"关联帧已发但 AP 完全不回"（assoc-resp 恒为 0）。
    // M1d58：PEER_ASSOC 之前先下发 WMM 参数（参考实现的 writeWMMCommand / 0x4006）。
    // 缺这条命令时固件没有 AC 参数表，QoS 数据帧（含 EAPOL）会被静默丢弃。
    {
        UInt8 wmm[16];
        wmmFromAp = false;
        for (UInt32 i = 0; i < scanBssCount; ++i) {
            if (bcmp(scanBss[i].mac, c.bssid, 6) != 0)
                continue;
            if (scanBss[i].wmmValid) {
                for (UInt32 k = 0; k < 16; ++k)
                    wmm[k] = scanBss[i].wmm[k];
                wmmFromAp = true;
            }
            break;
        }
        if (!wmmFromAp)
            Ath10k::defaultWmmParams(wmm);   // AP 未给 WMM IE：用规范默认值
        for (UInt32 k = 0; k < 16; ++k)
            negotiatedWmm[k] = wmm[k];
        negotiatedWmmValid = true;
        if (Ath10k::buildWMISetWmm(buf, Ath10k::kWMICommandBufferBytes,
                                   wmiEndpoint, static_cast<UInt8>(wmiSeq), wmm)) {
            if (submitConnectCommand(buf, Ath10k::kWmiSetWmmBytes, "SET_WMM"))
                ++wmmSends;
        }
    }

    if (joinPeerAssocPrepare) {
        if (!Ath10k::buildWMIPeerAssoc(buf, Ath10k::kWMICommandBufferBytes,
                                       wmiEndpoint, static_cast<UInt8>(wmiSeq), c)) {
            joinStatus = "join-build-peer-assoc";
            return false;
        }
        if (!submitConnectCommand(buf, Ath10k::wmiPeerAssocBytes(c), "PEER_ASSOC"))
            return false;
        // submitConnectCommand 成功 = 命令已入环且信用已归还，
        // 即固件确实消费了 PEER_ASSOC（参考实现同样以信用归还为该阶段的终点）。
        peerAssocCreditOk = true;
    }
    // M1d60：认证之前先校正 RSN 套件，保证随后的关联请求与 AP 相容
    applyApRsnCiphers();

    joinStage = 3;
    joinStatus = "join-prepared";
    return true;
}

bool Ath10kHal::
runJoinCompleteLocked()
{
    if (!joinEnabled)
        return false;
    if (txQueueLock) {
        IOLockLock(txQueueLock);
        const bool cleanupBlocked = connectionCleanupBlocked;
        IOLockUnlock(txQueueLock);
        if (cleanupBlocked) {
            joinStatus = "join-connection-cleanup-pending";
            return false;
        }
    }
    if (joinStage < 2)            // 2 = 已建 peer，3+ = 已 peer_assoc
        return false;
    if (joinStage >= 7) {
        // M1d111：net80211 可能重复派发 RUN。stage 7 已表示
        // PEER_ASSOC/PEER_AUTHORIZE/VDEV_UP 全部下发完成；再跑一遍会重复
        // VDEV_UP，真机随后在 EAPOL 阶段固件断言。
        ++joinCompleteSkips;
        return true;
    }

    Ath10k::WmiConnectParams c;
    if (!buildConnectParams("complete", c))
        return false;

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());

    // 关联响应已到（net80211 进了 RUN）：用最终协商结果刷新一次 peer 参数。
    // M1d44：可用 boot-arg ath10k_peerassoc_refresh=0 关掉，用于判断"第二次
    // PEER_ASSOC"是否也是固件断言的诱因（参考实现没有这次刷新）。
    if (joinPeerAssocRefresh) {
        if (!Ath10k::buildWMIPeerAssoc(buf, Ath10k::kWMICommandBufferBytes,
                                       wmiEndpoint, static_cast<UInt8>(wmiSeq), c)) {
            joinStatus = "join-build-peer-assoc";
            joinLastFailStage = "PEER_ASSOC(build)";
            joinLastFailReason = "build";
            return false;
        }
        ++joinPeerAssocAttempts;
        if (!submitConnectCommand(buf, Ath10k::wmiPeerAssocBytes(c), "PEER_ASSOC")) {
            ++joinPeerAssocFails;
            return false;
        }
        joinStage = 3;
    }

    // M1d44：命令顺序对齐参考实现（Ath10kMac 的 LinkStage 枚举：
    //   PeerAssoc → Authorize → Up → Barrier）。
    // M1d31 曾把它改成 Up → Authorize（当时把第 4 条命令失败归因于顺序，
    // 实际更可能是 CE3/信用问题）。真机 M1d43 证明：Up 之后发 PEER_AUTHORIZE，
    // 固件随即断言（EVENT_PENDING 常驻）。这里恢复参考实现的顺序，
    // boot-arg ath10k_auth_before_up=0 可切回旧顺序做对照。
    // 安全网络的取值仍是 `secure ? 0 : 1`，等 PTK 装好后由 installKey 补 1。
    const bool authorizeNow = !c.secure;
    bool authorizeOk = false;

    if (joinAuthorizeBeforeUp && joinStage < 5) {
        ++joinAuthorizeAttempts;
        ++peerAuthorizeSends;
        if (!Ath10k::buildWMIPeerAuthorize(buf, Ath10k::kWMICommandBufferBytes,
                                           wmiEndpoint, static_cast<UInt8>(wmiSeq),
                                           c.bssid, authorizeNow)) {
            joinLastFailStage = "PEER_AUTHORIZE(build)";
            joinLastFailReason = "build";
            return false;
        }
        // 失败不阻断：固件侧保持默认（未授权），密钥装好后还会再发一次 1
        authorizeOk = submitConnectCommand(buf, Ath10k::kWmiPeerAuthorizeBytes,
                                           "PEER_AUTHORIZE");
        if (!authorizeOk) {
            ++joinAuthorizeFails;
            ++peerAuthorizeFails;
            IOLog("Ath10kHal: PEER_AUTHORIZE(=%d, before-up) 失败（不阻断，Up 后重试）"
                  "reason=%s\n",
                  (int)authorizeNow, joinLastFailReason ? joinLastFailReason : "?");
        } else if (authorizeNow) {
            portAuthorized = true;
        }
        joinStage = 5;
    }

    if (joinStage < 6) {
        if (!Ath10k::buildWMIVdevUp(buf, Ath10k::kWMICommandBufferBytes,
                                    wmiEndpoint, static_cast<UInt8>(wmiSeq), c)) {
            joinStatus = "join-build-vdev-up";
            joinLastFailStage = "VDEV_UP(build)";
            joinLastFailReason = "build";
            return false;
        }
        ++joinVdevUpAttempts;
        vdevUpAid = c.aid;
        if (!submitConnectCommand(buf, Ath10k::kWmiVdevUpBytes, "VDEV_UP")) {
            ++joinVdevUpFails;
            return false;
        }
        joinStage = 6;
        // 参考实现在 vdev up 后**不重发** RX_RING_CFG，也不重置索引页。
        // 我们过去每次都 bzero 整环并重发配置；真机 M1d43 在 Up 之后固件断言。
        // 默认保持原环；ath10k_rxcfg_on_up 已被安全熔断，不能重新启用此实验路径。
        if (joinRxCfgOnUp) {
            if (!repostHttRxRing())
                IOLog("Ath10kHal: RX ring repost after vdev-up FAILED\n");
        } else {
            joinStatus = "join-vdev-up-no-rxcfg";
        }
    }

    // 默认顺序下若 before-up 那次失败（M1d28 就是这种情况），这里补发一次：
    // 开放网络的授权不能丢，否则数据面永远不通。
    if ((!joinAuthorizeBeforeUp || !authorizeOk) && joinStage < 7) {
        ++joinAuthorizeAttempts;
        ++peerAuthorizeSends;
        if (!Ath10k::buildWMIPeerAuthorize(buf, Ath10k::kWMICommandBufferBytes,
                                           wmiEndpoint, static_cast<UInt8>(wmiSeq),
                                           c.bssid, authorizeNow)) {
            joinLastFailStage = "PEER_AUTHORIZE(build)";
            joinLastFailReason = "build";
            joinStage = 7;
            return false;
        }
        if (!submitConnectCommand(buf, Ath10k::kWmiPeerAuthorizeBytes, "PEER_AUTHORIZE")) {
            ++joinAuthorizeFails;
            ++peerAuthorizeFails;
            joinStage = 7;
            joinStatus = "join-vdev-up-authorize-failed";
            IOLog("Ath10kHal: PEER_AUTHORIZE(=%d, after-up) 失败（不阻断）reason=%s\n",
                  (int)authorizeNow, joinLastFailReason ? joinLastFailReason : "?");
            publishScanResultsProperties();
            return true;
        }
        if (authorizeNow)
            portAuthorized = true;
        joinStage = 7;
    }
    // M1d91：参考实现的 VDEV_UP 之后还有 Barrier（0x1d001 / 0xa7100047），
    // 等固件确认 Up 已生效后才进入 Connected。这里补上；失败只记录，
    // 不阻断 net80211 的 RUN（先观察 EAPOL 是否恢复）。
    if (joinStage >= 6) {
        if (!runConnectionBarrier())
            IOLog("Ath10kHal: connection barrier FAILED status=%s（继续，但数据面可能不生效）\n",
                  connectionBarrierStatus ? connectionBarrierStatus : "?");
    }
    if (joinStage < 7)
        joinStage = 7;
    joinStatus = authorizeNow ? "join-authorized-open" : "join-wait-key";
    IOLog("Ath10kHal: JOIN 命令链完成 order=%s secure=%d aid=%u stage=%u\n",
          joinAuthorizeBeforeUp ? "auth-before-up" : "up-before-auth",
          (int)c.secure, vdevUpAid, joinStage);
    return true;
}

// 四步握手完成（PTK 装好）后再把 peer 置为已授权：
// 与 Linux ath10k 的 WMI_PEER_PARAM_AUTHORIZE 时机一致，也是参考实现的做法。
bool Ath10kHal::
submitPeerAuthorize(bool authorized)
{
    if (!joinEnabled || shuttingDown || !attached || !wmiTxBuffer.allocated())
        return false;
    struct ieee80211_node *ni = ic.ic_bss;
    if (!ni) {
        joinLastFailStage = "PEER_AUTHORIZE(no-bss)";
        joinLastFailReason = "no-bss";
        return false;
    }
    UInt8 bssid[6];
    for (UInt32 i = 0; i < 6; ++i)
        bssid[i] = ni->ni_bssid[i];
    if (portAuthorized == authorized)
        return true;                     // 状态一致，不重复下发

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    if (!Ath10k::buildWMIPeerAuthorize(buf, Ath10k::kWMICommandBufferBytes,
                                       wmiEndpoint, static_cast<UInt8>(wmiSeq),
                                       bssid, authorized)) {
        joinLastFailStage = "PEER_AUTHORIZE(build)";
        joinLastFailReason = "build";
        return false;
    }
    ++joinAuthorizeAttempts;
    ++peerAuthorizeSends;
    if (!submitConnectCommand(buf, Ath10k::kWmiPeerAuthorizeBytes, "PEER_AUTHORIZE")) {
        ++joinAuthorizeFails;
        ++peerAuthorizeFails;
        return false;
    }
    portAuthorized = authorized;
    joinStatus = authorized ? "join-key-authorized" : "join-key-unauthorized";
    return true;
}

// 扫描结果相关的轻量属性：每轮扫描结束后刷新，避免整组 publishHardwareProperties
// （约 150 次 setProperty）被高频重复执行。
void Ath10kHal::
publishScanResultsProperties()
{
    IOService *service = OSDynamicCast(IOService, getController());
    if (!service)
        return;

    publishNumber(service, "ath10k-pdev-setup-ok", pdevSetupOk ? 1 : 0);
    publishString(service, "ath10k-pdev-setup-status",
                  pdevSetupStatus ? pdevSetupStatus : "unknown");
    publishNumber(service, "ath10k-scan-setup-ok", scanSetupOk ? 1 : 0);
    publishNumber(service, "ath10k-scan-ok", scanOk ? 1 : 0);
    publishString(service, "ath10k-scan-status", scanStatus ? scanStatus : "unknown");
    publishNumber(service, "ath10k-scan-events", scanEvents);
    publishNumber(service, "ath10k-scan-mgmt", scanMgmtFrames);
    publishNumber(service, "ath10k-scan-started", scanStarted ? 1 : 0);
    publishNumber(service, "ath10k-scan-completed", scanCompleted ? 1 : 0);
    publishNumber(service, "ath10k-scan-reason", scanReason);
    publishNumber(service, "ath10k-scan-last-freq", scanLastFreq);
    publishNumber(service, "ath10k-scan-wait-ms", scanWaitMs);
    publishNumber(service, "ath10k-scan-bss-count", scanBssCount);
    publishNumber(service, "ath10k-scan-ev-started", scanEvStarted);
    publishNumber(service, "ath10k-scan-ev-completed", scanEvCompleted);
    publishNumber(service, "ath10k-scan-ev-bss-chan", scanEvBssChan);
    publishNumber(service, "ath10k-scan-ev-foreign-chan", scanEvForeignChan);
    publishNumber(service, "ath10k-scan-ev-other", scanEvOther);
    publishNumber(service, "ath10k-ce1-frames", ce1Frames);
    publishNumber(service, "ath10k-ce1-last-endpoint", ce1LastEndpoint);
    publishNumber(service, "ath10k-ce1-last-bytes", ce1LastBytes);

    // WMI TX 诊断：必须每轮刷新，否则看到的是 bring-up 时的旧值
    // （M1-c3 r1 真机判读时就被 wmi-tx-fail="none" 误导过一次）
    publishString(service, "ath10k-wmi-tx-fail", wmiTxFail ? wmiTxFail : "none");
    publishNumber(service, "ath10k-wmi-seq", wmiSeq);
    publishNumber(service, "ath10k-wmi-tx-src-write", wmiTxSrcWrite);
    publishNumber(service, "ath10k-wmi-tx-src-read", wmiTxSrcRead);
    publishNumber(service, "ath10k-wmi-tx-src-write-raw", wmiTxSrcWriteRaw);
    publishNumber(service, "ath10k-wmi-tx-src-read-raw", wmiTxSrcReadRaw);
    publishNumber(service, "ath10k-ce3-resyncs", ce3Resyncs);
    publishNumber(service, "ath10k-ce3-stale-recoveries", ce3StaleRecoveries);
    publishNumber(service, "ath10k-wake-asserted", wakeAsserted ? 1 : 0);
    publishNumber(service, "ath10k-target-awake", targetAwake ? 1 : 0);
    publishNumber(service, "ath10k-wake-retries", wakeRetries);
    publishHex32(service, "ath10k-last-rtc-state", lastRtcState);
    publishNumber(service, "ath10k-last-rtc-readable", lastRtcReadable ? 1 : 0);
    publishNumber(service, "ath10k-net80211-event-handler", ic.ic_event_handler ? 1 : 0);

    // M1-d 连接诊断（每轮刷新，避免再被旧值误导）
    publishString(service, "ath10k-join-status", joinStatus ? joinStatus : "not-run");
    publishString(service, "ath10k-build", kAth10kBuildTag);
    publishNumber(service, "ath10k-join-enabled", joinEnabled ? 1 : 0);
    publishNumber(service, "ath10k-join-stage", joinStage);
    publishNumber(service, "ath10k-join-commands", joinCommands);
    publishNumber(service, "ath10k-join-command-fails", joinCommandFails);
    publishNumber(service, "ath10k-mgmt-tx-submitted", mgmtTxSubmitted);
    publishNumber(service, "ath10k-mgmt-tx-completed", mgmtTxCompleted);
    publishNumber(service, "ath10k-mgmt-tx-failed", mgmtTxFailed);
    publishNumber(service, "ath10k-mgmt-tx-dropped", mgmtTxDropped);
    // M1d50：这些是**动态**诊断，必须放在 1 Hz 发布函数里。
    // 之前误放进 publishHardwareProperties()（只在 bring-up 调一次），
    // 导致 join-hist 恒为 "not-run"、join-work-runs 恒为 0，
    // 判读时被当成"worker 没跑"，白追了好几轮。
    publishHex32(service, "ath10k-fw-indicator-live", fwIndicator);
    publishNumber(service, "ath10k-firmware-crash", firmwareCrash ? 1 : 0);
    publishHex32(service, "ath10k-fw-crash-value", fwCrashValue);
    publishNumber(service, "ath10k-fw-pending-samples", fwPendingSamples);
    publishNumber(service, "ath10k-fw-crash-count", fwCrashCount);
    publishString(service, "ath10k-rx-pump-last-error",
                  rxPumpLastError ? rxPumpLastError : "none");
    publishNumber(service, "ath10k-vdev-up-aid", vdevUpAid);
    noteJoinStatus();
    publishNumber(service, "ath10k-join-triggered", joinTriggered ? 1 : 0);
    publishNumber(service, "ath10k-join-pending", joinTriggerPending ? 1 : 0);
    publishNumber(service, "ath10k-join-trigger-tick", joinTriggerTick);
    publishNumber(service, "ath10k-join-trigger-age",
                  joinTriggerTick ? (scanTickCount - joinTriggerTick) : 0);
    publishNumber(service, "ath10k-join-stuck-resets", joinStuckResets);
    publishNumber(service, "ath10k-join-watchdog-resets", joinWatchdogResets);
    publishNumber(service, "ath10k-join-lock-waits", joinLockWaits);
    publishNumber(service, "ath10k-join-work-runs", joinWorkRuns);
    publishNumber(service, "ath10k-join-complete-skips", joinCompleteSkips);
    publishNumber(service, "ath10k-join-state-drops", pendingStates.drops());
    publishNumber(service, "ath10k-join-queue-depth", pendingStates.count());
    publishNumber(service, "ath10k-join-lock-fails", joinLockFails);
    publishNumber(service, "ath10k-join-endscan-calls", joinEndScanCalls);
    publishNumber(service, "ath10k-join-post-endscan-state", joinPostEndScanState);
    publishNumber(service, "ath10k-join-cmd-vdev-start", joinCmdAttempts[0]);
    publishNumber(service, "ath10k-join-cmd-vdev-start-fails", joinCmdFails[0]);
    publishNumber(service, "ath10k-join-cmd-peer-create", joinCmdAttempts[1]);
    publishNumber(service, "ath10k-join-cmd-peer-create-fails", joinCmdFails[1]);
    publishNumber(service, "ath10k-join-cmd-peer-assoc", joinCmdAttempts[2]);
    publishNumber(service, "ath10k-join-cmd-peer-assoc-fails", joinCmdFails[2]);
    publishNumber(service, "ath10k-join-cmd-vdev-up", joinCmdAttempts[3]);
    publishNumber(service, "ath10k-join-cmd-vdev-up-fails", joinCmdFails[3]);
    publishNumber(service, "ath10k-join-cmd-authorize", joinCmdAttempts[4]);
    publishNumber(service, "ath10k-join-cmd-authorize-fails", joinCmdFails[4]);
    publishString(service, "ath10k-join-last-cmd", joinLastCmd ? joinLastCmd : "none");
    publishNumber(service, "ath10k-join-last-cmd-ok", joinLastCmdOk ? 1 : 0);
    {
        // "seq:status | seq:status ..." 最近 8 次变化，供一眼看时序
        char hist[400];
        UInt32 n = 0;
        const UInt32 first = joinHistCount > kJoinHistSlots ? joinHistCount - kJoinHistSlots : 0;
        for (UInt32 i = first; i < joinHistCount && n + 60 < sizeof(hist); ++i) {
            const char *h = joinHist[i % kJoinHistSlots];
            const UInt32 left = static_cast<UInt32>(sizeof(hist)) - n;
            const int wrote = snprintf(hist + n, left, "%s%s", n ? " | " : "", h);
            if (wrote <= 0 || static_cast<UInt32>(wrote) >= left)
                break;
            n += static_cast<UInt32>(wrote);
        }
        hist[n] = '\0';
        publishString(service, "ath10k-join-hist", n ? hist : "none");
    }
    publishNumber(service, "ath10k-auth-before-up", joinAuthorizeBeforeUp ? 1 : 0);
    publishNumber(service, "ath10k-rxcfg-on-up", joinRxCfgOnUp ? 1 : 0);
    publishNumber(service, "ath10k-peerassoc-refresh", joinPeerAssocRefresh ? 1 : 0);

    // TX ownership is mutated by CE1 completion and queue submit paths.
    // Snapshot it under txQueueLock, then publish after releasing the lock so
    // ioreg observers never race a completion or hold the TX lock in setProperty.
    UInt32 httTxOwnedSnapshot = 0, httTxKindSnapshot = 0, httTxAgeSnapshot = 0;
    UInt32 httTxCompletionSeenSnapshot = 0, httTxCompletionMismatchSnapshot = 0;
    UInt32 dataTxOwnedMask = 0, dataTxCompleteMask = 0;
    UInt32 dataTxPendingSnapshot = 0, dataTxOldestLiveMs = 0;
    UInt32 dataTxOldestSeenMsSnapshot = 0;
    if (txQueueLock) {
        IOLockLock(txQueueLock);
        const bool mgmtOwned = httTxOwned;
        httTxOwnedSnapshot = mgmtOwned ? 1u : 0u;
        httTxKindSnapshot = httTxKind;
        httTxAgeSnapshot = static_cast<UInt32>(
            mgmtOwned ? ath10kElapsedMs(httTxStartAbs) : 0);
        httTxCompletionSeenSnapshot = httTxCompletionSeen;
        httTxCompletionMismatchSnapshot = httTxCompletionMismatch;
        dataTxPendingSnapshot = static_cast<UInt32>(dataTxPending);
        dataTxOldestSeenMsSnapshot = dataTxOldestMs;
        for (UInt32 i = 0; i < kDataTxSlots; ++i) {
            if (dataTxSlots[i].owned) {
                dataTxOwnedMask |= 1u << i;
                const UInt32 age = static_cast<UInt32>(
                    ath10kElapsedMs(dataTxSlots[i].startAbs));
                if (age > dataTxOldestLiveMs)
                    dataTxOldestLiveMs = age;
            }
            if (dataTxSlots[i].complete)
                dataTxCompleteMask |= 1u << i;
        }
        IOLockUnlock(txQueueLock);
    }
    publishNumber(service, "ath10k-htt-tx-owned", httTxOwnedSnapshot);
    publishNumber(service, "ath10k-htt-tx-kind", httTxKindSnapshot);
    publishNumber(service, "ath10k-htt-tx-age-ms", httTxAgeSnapshot);
    publishNumber(service, "ath10k-htt-messages-live", httMessages);
    publishNumber(service, "ath10k-htt-last-type-live", httLastType);
    publishNumber(service, "ath10k-htt-tx-completion-seen",
                  httTxCompletionSeenSnapshot);
    publishNumber(service, "ath10k-htt-tx-completion-mismatch",
                  httTxCompletionMismatchSnapshot);
    publishNumber(service, "ath10k-tx-service-runs", txServiceRuns);
    publishNumber(service, "ath10k-tx-lock-skips", txQueueLockSkips);
    publishNumber(service, "ath10k-data-tx-slots", kDataTxSlots);
    publishNumber(service, "ath10k-data-tx-pending", dataTxPendingSnapshot);
    publishNumber(service, "ath10k-data-tx-owned-mask", dataTxOwnedMask);
    publishNumber(service, "ath10k-data-tx-complete-mask", dataTxCompleteMask);
    publishNumber(service, "ath10k-data-tx-oldest-ms", dataTxOldestLiveMs);
    publishNumber(service, "ath10k-data-tx-oldest-seen-ms",
                  dataTxOldestSeenMsSnapshot);
    publishNumber(service, "ath10k-data-tx-slot-drops", dataTxSlotDrops);
    publishNumber(service, "ath10k-data-tx-submitted", dataTxSubmitted);
    publishNumber(service, "ath10k-data-tx-completed", dataTxCompleted);
    publishNumber(service, "ath10k-data-tx-failed", dataTxFailed);
    publishNumber(service, "ath10k-data-tx-dropped", dataTxDropped);
    publishNumber(service, "ath10k-data-tx-eapol", dataTxEapol);
    publishNumber(service, "ath10k-rx-indications", rxIndications);
    publishNumber(service, "ath10k-rx-mpdus", rxMpdus);
    publishNumber(service, "ath10k-rx-delivered", rxDelivered);
    publishNumber(service, "ath10k-rx-dropped", rxDropped);
    publishNumber(service, "ath10k-rx-ind-bad", rxIndBad);
    publishNumber(service, "ath10k-rx-not-done", rxNotDone);
    publishNumber(service, "ath10k-rx-mode2-drops", rxMode2Drops);
    publishNumber(service, "ath10k-rx-mode2-delivered", rxMode2Delivered);
    publishNumber(service, "ath10k-rx-decap-mode",
                  static_cast<UInt32>(Ath10k::kRXDefaultDecapMode));
    publishNumber(service, "ath10k-rx-decap-format-drops", rxDecapFormatDrops);
    publishNumber(service, "ath10k-rx-last-status", rxLastStatus);
    publishNumber(service, "ath10k-rx-ring-reposts", rxRingReposts);
    publishNumber(service, "ath10k-rx-paddr-inds", rxPaddrInds);
    publishNumber(service, "ath10k-rx-paddr-msdus", rxPaddrMsdus);
    publishNumber(service, "ath10k-rx-paddr-raw-drops", rxPaddrRawDrops);
    publishNumber(service, "ath10k-rx-paddr-snap-llc-drops", rxPaddrSnapLlcDrops);
    publishNumber(service, "ath10k-rx-paddr-non-standalone-drops", rxPaddrNonStandaloneDrops);
    publishNumber(service, "ath10k-rx-paddr-fragment-indications", rxPaddrFragmentInds);
    publishNumber(service, "ath10k-rx-paddr-fragment-drops", rxPaddrFragmentDrops);
    publishNumber(service, "ath10k-rx-paddr-offload-indications", rxPaddrOffloadInds);
    publishNumber(service, "ath10k-rx-paddr-offload-drops", rxPaddrOffloadDrops);
    publishNumber(service, "ath10k-rx-frag-indications", rxFragIndications);
    publishNumber(service, "ath10k-rx-frag-unsupported-drops", rxFragUnsupportedDrops);
    publishNumber(service, "ath10k-fast-scan-completions", fastScanCompletions);
    publishNumber(service, "ath10k-scan-node-clears", scanNodeClears);
    publishNumber(service, "ath10k-vdev-start-channel", lastVdevStartChannel);
    publishNumber(service, "ath10k-vdev-start-freq", lastVdevStartFreq);
    publishNumber(service, "ath10k-vdev-start-phy", lastVdevStartPhyMode);
    publishNumber(service, "ath10k-vdev-start-replied", vdevStartReplied ? 1 : 0);
    publishNumber(service, "ath10k-vdev-start-status", vdevStartStatus);
    publishNumber(service, "ath10k-vdev-stop-issued", vdevStopIssued ? 1 : 0);
    publishNumber(service, "ath10k-vdev-stop-replied", vdevStopReplied ? 1 : 0);
    publishNumber(service, "ath10k-vdev-stop-reply-events", vdevStopReplyEvents);
    publishNumber(service, "ath10k-peer-mapped", peerMapped ? 1 : 0);
    publishNumber(service, "ath10k-peer-reused", peerReused);
    publishNumber(service, "ath10k-htt-peer-map-count", httPeerMapCount);
    publishNumber(service, "ath10k-scan-stop-sends", scanStopSends);
    publishNumber(service, "ath10k-scan-stop-waits", scanStopWaits);
    publishNumber(service, "ath10k-scan-stop-timeouts", scanStopTimeouts);
    publishNumber(service, "ath10k-scan-work-running", scanWorkRunning ? 1 : 0);
    publishNumber(service, "ath10k-scan-abort-requested", scanAbortRequested ? 1 : 0);
    publishNumber(service, "ath10k-tx-ce4-stalls", txCe4Stalls);
    publishNumber(service, "ath10k-wmi-pump-calls", wmiPumpCalls);
    publishNumber(service, "ath10k-wmi-pump-busy-skips", wmiPumpBusySkips);
    publishNumber(service, "ath10k-vdev-start-reply-events", vdevStartReplyEvents);
    publishNumber(service, "ath10k-wmi-frames-read", wmiFramesRead);
    publishNumber(service, "ath10k-wmi-credit-records", wmiCreditRecords);
    publishNumber(service, "ath10k-wmi-credit-foreign", wmiCreditForeign);
    publishNumber(service, "ath10k-wmi-credit-malformed", wmiCreditMalformed);
    publishNumber(service, "ath10k-wmi-credit-applied", wmiCreditApplied);
    publishNumber(service, "ath10k-ce1-credit-applied", ce1CreditApplied);
    publishNumber(service, "ath10k-ce1-credit-records", ce1CreditRecords);
    publishNumber(service, "ath10k-wmi-credit-rejects", wmiCreditRejects);
    publishNumber(service, "ath10k-wmi-last-cost", wmiLastCost);
    publishNumber(service, "ath10k-wmi-last-frame-bytes", wmiLastFrameBytes);
    publishNumber(service, "ath10k-wmi-last-available", wmiLastAvailable);
    publishNumber(service, "ath10k-wmi-last-outstanding", wmiLastOutstanding);
    publishString(service, "ath10k-wmi-parse-last-error",
                  wmiParseLastError ? wmiParseLastError : "none");
    publishNumber(service, "ath10k-rx-mgmt-frames", rxMgmtFrames);
    publishNumber(service, "ath10k-rx-mgmt-delivered", rxMgmtDelivered);
    publishNumber(service, "ath10k-mgmt-tx-deferred", mgmtTxDeferred);
    publishNumber(service, "ath10k-data-tx-deferred", dataTxDeferred);
    {
        static const char digits[] = "0123456789abcdef";
        // AP 的 RSN IE（来自信标）与关联请求里的 RSN IE，用于比对是否相容
        // M1d83 教训：原来取"RSN IE 最长的那条"，很容易发布成邻居 AP 的 IE，
        // 导致误判目标 AP 要求 PMF。现在优先按 ic_bss->ni_bssid 精确匹配。
        UInt32 best = 0;
        bool bestIsTarget = false;
        for (UInt32 i = 0; i < scanBssCount; ++i) {
            if (ic.ic_bss && scanBss[i].rsnLen &&
                bcmp(scanBss[i].mac, ic.ic_bss->ni_bssid, 6) == 0) {
                best = i;
                bestIsTarget = true;
                break;
            }
        }
        if (!bestIsTarget)
            for (UInt32 i = 1; i < scanBssCount; ++i)
                if (scanBss[i].rsnLen > scanBss[best].rsnLen)
                    best = i;
        char apHex[sizeof(scanBss[0].rsn) * 2 + 1];
        UInt32 pos = 0;
        if (scanBssCount) {
            const UInt32 n = scanBss[best].rsnLen < sizeof(scanBss[best].rsn)
                                 ? scanBss[best].rsnLen : sizeof(scanBss[best].rsn);
            for (UInt32 i = 0; i < n; ++i) {
                apHex[pos++] = digits[scanBss[best].rsn[i] >> 4];
                apHex[pos++] = digits[scanBss[best].rsn[i] & 15];
            }
        }
        apHex[pos] = '\0';
        publishString(service, "ath10k-ap-rsn-ie", pos ? apHex : "(none)");

        char asHex[sizeof(assocRsn) * 2 + 1];
        pos = 0;
        const UInt32 n = assocRsnLen < sizeof(assocRsn) ? assocRsnLen : sizeof(assocRsn);
        for (UInt32 i = 0; i < n; ++i) {
            asHex[pos++] = digits[assocRsn[i] >> 4];
            asHex[pos++] = digits[assocRsn[i] & 15];
        }
        asHex[pos] = '\0';
        publishString(service, "ath10k-assoc-rsn-ie", pos ? asHex : "(none)");
    }
    {
        static const char digits[] = "0123456789abcdef";
        const struct { const char *name; const UInt8 *data; UInt32 len; } hexItems[] = {
            { "ath10k-ap-ht-caps",    apHtCaps,    apHtCapsLen },
            { "ath10k-assoc-ht-caps", assocHtCaps, assocHtCapsLen },
            { "ath10k-assoc-frame",   assocHead,   assocHeadLen },
        };
        for (UInt32 k = 0; k < sizeof(hexItems) / sizeof(hexItems[0]); ++k) {
            char hex[sizeof(assocHead) * 2 + 1];
            UInt32 pos = 0;
            for (UInt32 i = 0; i < hexItems[k].len; ++i) {
                hex[pos++] = digits[hexItems[k].data[i] >> 4];
                hex[pos++] = digits[hexItems[k].data[i] & 15];
            }
            hex[pos] = '\0';
            publishString(service, hexItems[k].name, pos ? hex : "(none)");
        }
    }
    for (UInt32 i = 0; i < 5; ++i) {
        char name[40];
        static const char digits[] = "0123456789";
        const char *base = "ath10k-mgmt-tx-status-hist-";
        UInt32 k = 0;
        while (base[k]) { name[k] = base[k]; ++k; }
        name[k++] = digits[i];
        name[k] = '\0';
        publishNumber(service, name, mgmtTxStatusHist[i]);
    }
    publishNumber(service, "ath10k-htt-endpoint-max-msg", httMaxMessageSize);
    publishNumber(service, "ath10k-autojoin-applied", autoJoinApplied ? 1 : 0);
    publishNumber(service, "ath10k-des-esslen", ic.ic_des_esslen);
    publishNumber(service, "ath10k-assoc-privacy-fixups", assocPrivacyFixups);
    publishNumber(service, "ath10k-mgmt-tx-last-len", mgmtTxLastLen);
    publishNumber(service, "ath10k-mgmt-tx-last-desc", mgmtTxLastDescBytes);
    publishNumber(service, "ath10k-mgmt-tx-completed-auth", mgmtTxCompletedAuth);
    publishNumber(service, "ath10k-mgmt-tx-completed-assoc", mgmtTxCompletedAssoc);
    publishNumber(service, "ath10k-wmm-sends", wmmSends);
    publishNumber(service, "ath10k-rsn-fixups", rsnFixups);
    publishNumber(service, "ath10k-rsn-group", rsnChosenGroup);
    publishNumber(service, "ath10k-pmf-ap-caps", pmfApCaps);
    publishNumber(service, "ath10k-pmf-requested", pmfRequested ? 1 : 0);
    publishNumber(service, "ath10k-pmf-fixups", pmfFixups);
    publishNumber(service, "ath10k-auth-pad-applied", authPadApplied);
    publishNumber(service, "ath10k-assoc-tx-count", assocTxCount);
    publishNumber(service, "ath10k-assoc-variant-sent", assocVariantSent);
    publishNumber(service, "ath10k-assoc-resp-count", assocRespCount);
    publishNumber(service, "ath10k-assoc-variant-resp", assocVariantResp);
    publishNumber(service, "ath10k-assoc-variants", joinAssocVariants ? 1 : 0);
    publishNumber(service, "ath10k-assoc-retry", assocRetryEnabled ? 1 : 0);
    publishNumber(service, "ath10k-assoc-tx-count", assocTxCount);
    publishNumber(service, "ath10k-assoc-resp-seen", assocRespSeen ? 1 : 0);
    publishNumber(service, "ath10k-assoc-retry-wanted", assocRetryWanted ? 1 : 0);
    publishNumber(service, "ath10k-peerassoc-authorize", joinPeerAssocAuthorize ? 1 : 0);
    publishNumber(service, "ath10k-txpower", joinTxPowerHalfDbm);
    publishNumber(service, "ath10k-rx-recycle", rxRecycleEnabled ? 1 : 0);
    publishNumber(service, "ath10k-conn-barrier", joinConnectionBarrier ? 1 : 0);
    publishNumber(service, "ath10k-conn-barrier-ok", connectionBarrierOk ? 1 : 0);
    publishString(service, "ath10k-conn-barrier-status",
                  connectionBarrierStatus ? connectionBarrierStatus : "unknown");
    publishNumber(service, "ath10k-conn-barrier-replies", connectionBarrierReplies);
    publishNumber(service, "ath10k-assoc-resp-cap", assocRespCap);
    publishNumber(service, "ath10k-assoc-resp-status", assocRespStatus);
    publishNumber(service, "ath10k-assoc-resp-aid", assocRespAid);
    publishNumber(service, "ath10k-join-entered-run", joinEnteredRun);
    publishNumber(service, "ath10k-target-rsn-len", targetRsnLen);
    publishNumber(service, "ath10k-target-rsn-group", targetRsnGroup);
    publishNumber(service, "ath10k-target-rsn-pairwise", targetRsnPairwise);
    publishHex32(service, "ath10k-target-rsn-caps", targetRsnCaps);
    publishNumber(service, "ath10k-autojoin-psk-derived", autoJoinPskDerived);
    publishNumber(service, "ath10k-autojoin-psk-len", autoJoinPskLen);
    publishNumber(service, "ath10k-wmm-from-ap", wmmFromAp ? 1 : 0);
    publishNumber(service, "ath10k-peer-state-events", peerStateEvents);
    publishNumber(service, "ath10k-peer-state-flags", peerStateFlags);
    publishNumber(service, "ath10k-peerassoc-credit-ok", peerAssocCreditOk ? 1 : 0);
    publishNumber(service, "ath10k-mgmt-tx-deferred-retries", mgmtRetryDeferred);
    publishNumber(service, "ath10k-scan-stop-ok", scanStopOk);
    publishNumber(service, "ath10k-peer-id", peerId);
    publishNumber(service, "ath10k-peer-vdev", peerVdevId);
    UInt32 peerMapCount = 0, peerMapRejected = 0, peerUnmapCount = 0;
    UInt32 peerUnmapUnknown = 0, peerUnmapWaitCount = 0, peerUnmapTimeoutCount = 0;
    bool peerMapPoisoned = false, peerDeletePending = false;
    if (txQueueLock) {
        IOLockLock(txQueueLock);
        peerMapCount = peerMapTracker.mappedCount();
        peerMapPoisoned = peerMapTracker.poisoned();
        peerMapRejected = httPeerMapRejected;
        peerUnmapCount = httPeerUnmapCount;
        peerUnmapUnknown = httPeerUnmapUnknown;
        peerUnmapWaitCount = peerUnmapWaits;
        peerUnmapTimeoutCount = peerUnmapTimeouts;
        peerDeletePending = peerDeleteAwaitingUnmap;
        IOLockUnlock(txQueueLock);
    }
    publishNumber(service, "ath10k-peer-map-count", peerMapCount);
    publishNumber(service, "ath10k-peer-map-poisoned", peerMapPoisoned ? 1 : 0);
    publishNumber(service, "ath10k-peer-map-rejected", peerMapRejected);
    publishNumber(service, "ath10k-peer-unmap-count", peerUnmapCount);
    publishNumber(service, "ath10k-peer-unmap-unknown", peerUnmapUnknown);
    publishNumber(service, "ath10k-peer-unmap-waits", peerUnmapWaitCount);
    publishNumber(service, "ath10k-peer-unmap-timeouts", peerUnmapTimeoutCount);
    publishNumber(service, "ath10k-peer-delete-awaiting-unmap",
                  peerDeletePending ? 1 : 0);
    publishNumber(service, "ath10k-rx-amsdu-groups-started", rxAmsduGroupsStarted);
    publishNumber(service, "ath10k-rx-amsdu-groups-completed", rxAmsduGroupsCompleted);
    publishNumber(service, "ath10k-rx-amsdu-groups-dropped", rxAmsduGroupsDropped);
    publishNumber(service, "ath10k-rx-amsdu-members-delivered", rxAmsduMembersDelivered);
    publishNumber(service, "ath10k-rx-amsdu-pending-members", rxAmsduGroup.count());
    publishNumber(service, "ath10k-peerassoc-prepare", joinPeerAssocPrepare ? 1 : 0);
    publishNumber(service, "ath10k-auth-frame-count", authFrameCount);
    publishNumber(service, "ath10k-auth-frame-len", authFrameLen);
    {
        static const char digits[] = "0123456789abcdef";
        char hex[sizeof(authFramePrefix) * 2 + 1];
        UInt32 pos = 0;
        const UInt32 n = authFrameLen < sizeof(authFramePrefix)
                             ? authFrameLen : sizeof(authFramePrefix);
        for (UInt32 i = 0; i < n; ++i) {
            hex[pos++] = digits[authFramePrefix[i] >> 4];
            hex[pos++] = digits[authFramePrefix[i] & 15];
        }
        hex[pos] = '\0';
        publishString(service, "ath10k-auth-frame-prefix", pos ? hex : "(none)");
    }
    publishNumber(service, "ath10k-key-installed", keyInstalled);
    publishNumber(service, "ath10k-key-calls", keyCalls);
    publishNumber(service, "ath10k-key-pair", keyPairInstalled);
    publishNumber(service, "ath10k-key-group", keyGroupInstalled);
    publishNumber(service, "ath10k-key-fails", keyFails);
    // M1d43：四步握手专项判读（M3 到底有没有到、以什么形态到）
    publishNumber(service, "ath10k-peer-authorized", portAuthorized ? 1 : 0);
    publishNumber(service, "ath10k-peer-authorize-sends", peerAuthorizeSends);
    publishNumber(service, "ath10k-peer-authorize-fails", peerAuthorizeFails);
    publishNumber(service, "ath10k-rx-data-frames", rxDataFrames);
    publishNumber(service, "ath10k-rx-eapol-seen", rxEapolSeen);
    publishNumber(service, "ath10k-rx-eapol-delivered", rxEapolDelivered);
    publishNumber(service, "ath10k-rx-eapol-msg1", eapolRxMsg1);
    publishNumber(service, "ath10k-rx-eapol-msg3", eapolRxMsg3);
    publishNumber(service, "ath10k-rx-eapol-other", eapolRxOther);
    publishHex32(service, "ath10k-rx-eapol-last-info", eapolRxLastInfo);
    publishNumber(service, "ath10k-eapol-rx-supp-state", eapolRxLastSuppState);
    publishNumber(service, "ath10k-eapol-rx-rsn-state", eapolRxLastRsnState);
    publishNumber(service, "ath10k-eapol-rx-ni-flags", eapolRxLastNiFlags);
    publishNumber(service, "ath10k-eapol-rx-node-is-bss", eapolRxLastNodeIsBss);
    publishNumber(service, "ath10k-eapol-rx-ieee-state", eapolRxLastIeeeState);
    // M1d132：EAPOL 进入 net80211 四步握手的判据。
    // is_rx_eapol_key 只在 ieee80211_eapol_key_input 入口自增
    // （ieee80211_pae_input.c:116）；它为 0 说明帧根本没进 EAPOL 解析。
    publishNumber(service, "ath10k-ns-rx-eapol-key", ic.ic_stats.is_rx_eapol_key);
    publishHex32(service, "ath10k-eapol-rx-flags", eapolRxLastFlags);
    publishNumber(service, "ath10k-eapol-rx-protos", eapolRxLastProtos);
    publishNumber(service, "ath10k-eapol-rx-replay-ok", eapolRxLastReplayOk);
    publishNumber(service, "ath10k-eapol-rx-replaycnt", eapolRxLastReplayCnt);
    publishNumber(service, "ath10k-rsn-supp-repairs", rsnSuppRepairs);
    publishNumber(service, "ath10k-ni-pmk-repairs", niPmkRepairs);
    publishNumber(service, "ath10k-eapol-inline-rsn-repairs", eapolInlineRsnRepairs);
    publishNumber(service, "ath10k-rsn-new-ptk-repairs", rsnNewPtkRepairs);
    publishNumber(service, "ath10k-ni-rsn-supp-state",
                  ic.ic_bss ? (UInt32)ic.ic_bss->ni_rsn_supp_state : 0);
    publishNumber(service, "ath10k-ni-rsn-state",
                  ic.ic_bss ? (UInt32)ic.ic_bss->ni_rsn_state : 0);
    publishNumber(service, "ath10k-ni-flags",
                  ic.ic_bss ? ic.ic_bss->ni_flags : 0);
    publishNumber(service, "ath10k-ni-rsncipher",
                  ic.ic_bss ? ic.ic_bss->ni_rsncipher : 0);
    publishNumber(service, "ath10k-ni-rsngroupcipher",
                  ic.ic_bss ? ic.ic_bss->ni_rsngroupcipher : 0);
    // 握手诊断只保留计数、长度、消息编号和状态，不保存或输出密钥与帧内容。
    publishNumber(service, "ath10k-tx-eapol-msg2", eapolTxMsg2);
    publishHex32(service, "ath10k-tx-eapol-last-info", eapolTxLastInfo);
    publishNumber(service, "ath10k-tx-eapol-frame-len", eapolTxFrameLen);
    publishNumber(service, "ath10k-eapol-anonce-count", eapolAnonceCount);
    publishNumber(service, "ath10k-tx-eapol-frame-count", eapolTxFrameCount);
    for (UInt32 h = 0; h < kEapolHist; ++h) {
        char name[48];
        snprintf(name, sizeof(name), "ath10k-tx-eapol-frame-len%u", h);
        publishNumber(service, name, eapolTxFrameLenHist[h]);
    }
    publishNumber(service, "ath10k-rx-eapol-msg1-frame-count", eapolMsg1FrameCount);
    for (UInt32 h = 0; h < kEapolHist; ++h) {
        char name[56];
        snprintf(name, sizeof(name), "ath10k-rx-eapol-msg1-frame-len%u", h);
        publishNumber(service, name, eapolMsg1FrameLenHist[h]);
    }
    publishNumber(service, "ath10k-force-psk", forceAutoJoinPsk ? 1 : 0);
    publishNumber(service, "ath10k-psk-reasserts", autoJoinPskReasserts);
    publishNumber(service, "ath10k-ni-rsnakms",
                  ic.ic_bss ? (UInt32)ic.ic_bss->ni_rsnakms : 0);
    publishHex32(service, "ath10k-ic-caps", ic.ic_caps);
    {
        static const char digits[] = "0123456789abcdef";
        const UInt32 n = ic.ic_des_esslen < IEEE80211_NWID_LEN
                             ? ic.ic_des_esslen : IEEE80211_NWID_LEN;
        char saltHex[IEEE80211_NWID_LEN * 2 + 1];
        UInt32 pos = 0;
        for (UInt32 i = 0; i < n; ++i) {
            saltHex[pos++] = digits[ic.ic_des_essid[i] >> 4];
            saltHex[pos++] = digits[ic.ic_des_essid[i] & 15];
        }
        saltHex[pos] = '\0';
        publishString(service, "ath10k-des-essid-hex", pos ? saltHex : "(empty)");
    }
    publishNumber(service, "ath10k-rx-mode2-eapol", rxMode2Eapol);
    publishNumber(service, "ath10k-rx-protected", rxProtected);
    publishNumber(service, "ath10k-rx-protected-drops", rxProtectedDrops);
    publishNumber(service, "ath10k-rx-hwdec", rxHwdec);
    publishNumber(service, "ath10k-rx-bsd-input", rxBsdInput);
    publishNumber(service, "ath10k-rx-null-frames", rxNullFrames);
    publishNumber(service, "ath10k-rx-qos-stripped", rxQosStripped);
    publishNumber(service, "ath10k-rx-decap-fixups", rxDecapFixups);
    publishNumber(service, "ath10k-rx-sniff-count", rxSniffCount);
    for (UInt32 i = 0; i < kRxSniffSlots; ++i) {
        char key[32];
        snprintf(key, sizeof(key), "ath10k-rx-sniff-len%u", i);
        publishNumber(service, key, rxSniffLen[i]);
    }
    // M1d123：固件 SET_KEY 的实际确认（HTT type 0x0b）
    publishNumber(service, "ath10k-sec-ind-count", secIndCount);
    publishNumber(service, "ath10k-sec-ind-pair-ccmp", secIndPairCcmp);
    publishNumber(service, "ath10k-sec-ind-group-tkip", secIndGroupTkip);
    publishNumber(service, "ath10k-sec-ind-group-ccmp", secIndGroupCcmp);
    publishNumber(service, "ath10k-sec-ind-other", secIndOther);
    publishHex32(service, "ath10k-sec-ind-last-flags", secIndLastFlags);
    publishNumber(service, "ath10k-sec-ind-last-peer", secIndLastPeer);
    // M1d123：net80211 的 RX drop 原因（判断 Offer 是否被上层过滤）
    publishNumber(service, "ath10k-ns-rx-unencrypted", ic.ic_stats.is_rx_unencrypted);
    publishNumber(service, "ath10k-ns-rx-nowep", ic.ic_stats.is_rx_nowep);
    publishNumber(service, "ath10k-ns-rx-dup", ic.ic_stats.is_rx_dup);
    publishNumber(service, "ath10k-ns-rx-wrongbss", ic.ic_stats.is_rx_wrongbss);
    publishNumber(service, "ath10k-ns-rx-notassoc", ic.ic_stats.is_rx_notassoc);
    publishNumber(service, "ath10k-ns-rx-decap", ic.ic_stats.is_rx_decap);
    publishNumber(service, "ath10k-ns-rx-unauth", ic.ic_stats.is_rx_unauth);
    publishNumber(service, "ath10k-ns-rx-mcastecho", ic.ic_stats.is_rx_mcastecho);
    publishNumber(service, "ath10k-ns-ccmp-replays", ic.ic_stats.is_ccmp_replays);
    publishNumber(service, "ath10k-ns-ccmp-dec-errs", ic.ic_stats.is_ccmp_dec_errs);
    publishNumber(service, "ath10k-ns-tkip-replays", ic.ic_stats.is_tkip_replays);
    publishNumber(service, "ath10k-ns-tkip-icv-errs", ic.ic_stats.is_tkip_icv_errs);
    publishNumber(service, "ath10k-ns-rx-eapol-badmic", ic.ic_stats.is_rx_eapol_badmic);
    publishNumber(service, "ath10k-ns-rx-eapol-replay", ic.ic_stats.is_rx_eapol_replay);
    // M1d139：ic_bss 节点标志，用于真机直接确认 NODE_RXPROT(0x8) 是否置位
    publishNumber(service, "ath10k-bss-ni-flags",
                  ic.ic_bss ? static_cast<UInt32>(ic.ic_bss->ni_flags) : 0u);
    publishNumber(service, "ath10k-rx-deferred", rxDeferredOk);
    publishNumber(service, "ath10k-rx-deferred-overflow", rxDeferredOverflow);
    publishNumber(service, "ath10k-data-tx-secured", dataTxSecured);
    publishNumber(service, "ath10k-data-tx-last-tid", dataTxLastTid);
    publishNumber(service, "ath10k-data-tx-last-flags", dataTxLastFlags);
    publishNumber(service, "ath10k-wmi-reclaim-timeouts", wmiReclaimTimeouts);
    publishNumber(service, "ath10k-wmi-reclaim-pump-fails", wmiReclaimPumpFails);
    publishNumber(service, "ath10k-rx-repost-resyncs", rxRepostResyncs);
    publishNumber(service, "ath10k-rx-repost-failures", rxRepostFailures);
    publishNumber(service, "ath10k-join-request-seq", joinRequestSeq);
    publishNumber(service, "ath10k-join-triggers-this-request", joinTriggersForSeq);
    publishNumber(service, "ath10k-join-abort-resets", joinAbortResets);
    publishNumber(service, "ath10k-mgmt-tx-retries", mgmtTxRetries);
    publishNumber(service, "ath10k-mgmt-tx-retry-success", mgmtTxRetrySuccess);
    publishNumber(service, "ath10k-mgmt-tx-async-retries", mgmtTxAsyncRetries);
    publishNumber(service, "ath10k-mgmt-tx-timeouts", mgmtTxTimeouts);
    publishNumber(service, "ath10k-mgmt-tx-last-status", mgmtTxLastStatus);
    publishString(service, "ath10k-mgmt-tx-fail-reason",
                  mgmtTxFailReason ? mgmtTxFailReason : "none");
    publishNumber(service, "ath10k-tx-watchdog-recoveries", txWatchdogRecoveries);
    publishNumber(service, "ath10k-data-tx-unconfirmed", dataTxUnconfirmed);
    publishNumber(service, "ath10k-data-tx-async-completions", dataTxAsyncCompletions);
    publishNumber(service, "ath10k-data-tx-last-status", dataTxLastStatus);
    publishNumber(service, "ath10k-data-tx-last-len", dataTxLastLen);
    publishNumber(service, "ath10k-eapol-priority-sends", eapolPrioritySends);
    publishNumber(service, "ath10k-data-skip-drops", dataSkipDrops);
    publishNumber(service, "ath10k-data-tx-held-handshake", dataTxHeldForHandshake);
    for (UInt32 i = 0; i < 8; ++i) {
        char name[48];
        snprintf(name, sizeof(name), "ath10k-data-tx-status-hist-%u", i);
        publishNumber(service, name, dataTxStatusHist[i]);
    }
    publishNumber(service, "ath10k-key-last-cipher", keyLastCipher);
    publishNumber(service, "ath10k-key-last-group", keyLastGroup);
    publishNumber(service, "ath10k-key-last-len", keyLastLen);
    publishNumber(service, "ath10k-key-last-index", keyLastIndex);
    publishNumber(service, "ath10k-key-credit-retries", keyCreditRetries);
    publishNumber(service, "ath10k-join-peerassoc-attempts", joinPeerAssocAttempts);
    publishNumber(service, "ath10k-join-peerassoc-fails", joinPeerAssocFails);
    publishNumber(service, "ath10k-mgmt-assoc-seen", mgmtAssocSeen);
    publishNumber(service, "ath10k-scan-directed", scanDirected);
    publishNumber(service, "ath10k-scan-channels-used", scanChannelCountUsed);
    publishNumber(service, "ath10k-mgmt-assoc-ielen", mgmtLastIeLen);
    publishString(service, "ath10k-mgmt-assoc-ietags",
                  mgmtLastIeTags[0] ? mgmtLastIeTags : "none");
    publishString(service, "ath10k-wmi-event-status",
                  wmiEventStatus ? wmiEventStatus : "none");
    publishString(service, "ath10k-wmi-tx-fail", wmiTxFail ? wmiTxFail : "none");
    publishString(service, "ath10k-join-last-fail-stage",
                  joinLastFailStage ? joinLastFailStage : "none");
    publishString(service, "ath10k-join-last-fail-reason",
                  joinLastFailReason ? joinLastFailReason : "none");
    publishNumber(service, "ath10k-join-authorize-attempts", joinAuthorizeAttempts);
    publishNumber(service, "ath10k-join-authorize-fails", joinAuthorizeFails);
    publishNumber(service, "ath10k-join-vdevup-attempts", joinVdevUpAttempts);
    publishNumber(service, "ath10k-join-vdevup-fails", joinVdevUpFails);
    publishNumber(service, "ath10k-mgmt-rx-total", mgmtRxTotal);
    publishNumber(service, "ath10k-mgmt-rx-auth", mgmtRxAuth);
    publishNumber(service, "ath10k-mgmt-rx-assoc-resp", mgmtRxAssocResp);
    publishNumber(service, "ath10k-mgmt-rx-deauth", mgmtRxDeauth);
    publishNumber(service, "ath10k-mgmt-rx-deauth-reason", mgmtRxDeauthReason);
    {
        char mac[24];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mgmtRxDeauthSource[0], mgmtRxDeauthSource[1], mgmtRxDeauthSource[2],
                 mgmtRxDeauthSource[3], mgmtRxDeauthSource[4], mgmtRxDeauthSource[5]);
        publishString(service, "ath10k-mgmt-rx-deauth-source", mac);
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mgmtRxDeauthBssid[0], mgmtRxDeauthBssid[1], mgmtRxDeauthBssid[2],
                 mgmtRxDeauthBssid[3], mgmtRxDeauthBssid[4], mgmtRxDeauthBssid[5]);
        publishString(service, "ath10k-mgmt-rx-deauth-bssid", mac);
    }
    publishNumber(service, "ath10k-mgmt-rx-other", mgmtRxOther);
    publishNumber(service, "ath10k-mgmt-rx-last-subtype", mgmtRxLastSubtype);
    publishNumber(service, "ath10k-mgmt-rx-last-state", mgmtRxLastState);
    // M1d81：MGMT_RX 的 status 分布 + 最近 8 条 (subtype/channel/status) 轨迹。
    // 判读：轨迹里出现 "10/11/0" → 关联响应确实收到过；出现 "10/11/<非0>" →
    //       是我们原来 `mgmtStatus==0` 的过滤把它丢了。
    publishNumber(service, "ath10k-mgmt-rx-status0", mgmtRxStatusZero);
    publishNumber(service, "ath10k-mgmt-rx-statusnz", mgmtRxStatusNonZero);
    publishNumber(service, "ath10k-mgmt-rx-last-status", mgmtRxLastStatus);
    {
        char buf[8 * 12 + 1];
        UInt32 n = 0;
        buf[0] = 0;
        const UInt32 total = mgmtRxTracePos < 8 ? mgmtRxTracePos : 8;
        for (UInt32 i = 0; i < total; ++i) {
            const UInt32 idx = (mgmtRxTracePos - total + i) & 7;
            const int w = snprintf(buf + n, sizeof(buf) - n, "%s%02x/%u/%u",
                                   i ? " " : "",
                                   mgmtRxTrace[idx].subtype,
                                   mgmtRxTrace[idx].channel,
                                   mgmtRxTrace[idx].status);
            if (w <= 0 || (UInt32)w >= sizeof(buf) - n) break;
            n += (UInt32)w;
        }
        publishString(service, "ath10k-mgmt-rx-trace", total ? buf : "(none)");
    }
    {
        // 最近 16 帧 subtype，按时间顺序拼成字符串（十六进制）
        char buf[16 * 3 + 1];
        UInt32 n = 0;
        const UInt32 total = mgmtRxHistPos < 16 ? mgmtRxHistPos : 16;
        for (UInt32 i = 0; i < total; ++i) {
            const UInt32 idx = (mgmtRxHistPos - total + i) & 15;
            const UInt8 v = mgmtRxHist[idx];
            buf[n++] = "0123456789abcdef"[(v >> 4) & 0xf];
            buf[n++] = "0123456789abcdef"[v & 0xf];
            buf[n++] = ' ';
        }
        buf[n ? n - 1 : 0] = '\0';
        publishString(service, "ath10k-mgmt-rx-hist", buf);
    }
    // CE1 / HTT 实时状态（之前只在 bring-up 发布，导致判读全是旧值）
    publishNumber(service, "ath10k-htt-messages", httMessages);
    publishNumber(service, "ath10k-htt-last-type", httLastType);
    publishNumber(service, "ath10k-ce1-frames", ce1Frames);
    publishNumber(service, "ath10k-ce1-last-bytes", ce1LastBytes);
    publishNumber(service, "ath10k-ce1-last-endpoint", ce1LastEndpoint);
    publishNumber(service, "ath10k-rx-ring-posted", httRxRingPosted);
    publishNumber(service, "ath10k-rx-idx-read", httRxReadIdx);
    publishNumber(service, "ath10k-rx-idx-write", httRxWriteIdx);
    publishNumber(service, "ath10k-rx-paddr-firmware-owned", httRxOwnership.firmwareOwnedCount());
    publishNumber(service, "ath10k-rx-paddr-host-owned", httRxOwnership.hostOwnedCount());
    publishNumber(service, "ath10k-rx-paddr-ownership-errors", rxPaddrOwnershipErrors);
    publishNumber(service, "ath10k-rx-paddr-not-done", rxPaddrNotDone);
    publishNumber(service, "ath10k-rx-paddr-recycled", rxPaddrRecycled);
    publishNumber(service, "ath10k-rx-paddr-recycle-failures", rxPaddrRecycleFailures);
    publishNumber(service, "ath10k-rx-paddr-pool-sync-failures", rxPaddrPoolSyncFailures);
    publishNumber(service, "ath10k-rx-paddr-pending", rxPaddrOrdered.count());
    publishNumber(service, "ath10k-rx-paddr-pending-high", rxPaddrPendingHigh);
    publishNumber(service, "ath10k-rx-paddr-pending-retries", rxPaddrPendingRetries);
    publishNumber(service, "ath10k-rx-paddr-pending-drops", rxPaddrPendingDrops);
    if (httRxIndex.allocated()) {
        const auto *idx = static_cast<const UInt8 *>(httRxIndex.virtualAddress());
        publishNumber(service, "ath10k-rx-idx-page0", Ath10k::wmiReadLE32(idx));
        publishNumber(service, "ath10k-rx-idx-page1", Ath10k::wmiReadLE32(idx + 4));
    }
    publishNumber(service, "ath10k-join-feed-ok", joinFeedOk);
    publishNumber(service, "ath10k-join-trigger-checks", joinTriggerChecks);
    publishNumber(service, "ath10k-scan-timer-fires", scanTimerFires);
    publishNumber(service, "ath10k-join-target-misses", joinTargetMisses);
    publishNumber(service, "ath10k-join-trigger-count", joinTriggerCount);
    publishNumber(service, "ath10k-newstate-calls", newstateCalls);
    publishNumber(service, "ath10k-newstate-scan", newstateScanCalls);
    publishNumber(service, "ath10k-newstate-is-ours",
                  (ic.ic_newstate == ath_newstate) ? 1 : 0);
    publishNumber(service, "ath10k-newstate-softc-miss", gNewstateSoftcMiss);
    publishNumber(service, "ath10k-newstate-last", newstateLastState);
    publishNumber(service, "ath10k-if-softc-ours",
                  (ic.ic_ac.ac_if.if_softc == static_cast<void *>(this)) ? 1 : 0);
    {
        char buf[24];
        snprintf(buf, sizeof(buf), "0x%08x", (unsigned)(uintptr_t)&ic);
        publishString(service, "ath10k-hal-ic-ptr", buf);
        snprintf(buf, sizeof(buf), "0x%08x",
                 (unsigned)(uintptr_t)(void (*)(struct ieee80211com *, int, void *))ath_newstate);
        publishString(service, "ath10k-hal-fn-ptr", buf);
        snprintf(buf, sizeof(buf), "0x%08x", (unsigned)(uintptr_t)(ItlHalService *)this);
        publishString(service, "ath10k-hal-this-ptr", buf);
    }
    publishNumber(service, "ath10k-rx-pump-running", rxPumpIsRunning() ? 1 : 0);
    publishNumber(service, "ath10k-rx-pump-events", rxPumpEvents);
    publishNumber(service, "ath10k-rx-pump-errors", rxPumpErrors);
    // WCL / net80211 侧的连接意图（判断"点了网络但驱动没看到"用）
    publishNumber(service, "ath10k-wcl-join-requested", ic.ic_wcl_join_requested ? 1 : 0);
    publishNumber(service, "ath10k-wcl-scan-requested", ic.ic_wcl_scan_requested ? 1 : 0);
    publishNumber(service, "ath10k-wcl-mac-reconfig", ic.ic_wcl_mac_reconfig ? 1 : 0);
    {
        char hostMac[24];
        char lastMac[24];
        snprintf(hostMac, sizeof(hostMac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 ic.ic_myaddr[0], ic.ic_myaddr[1], ic.ic_myaddr[2],
                 ic.ic_myaddr[3], ic.ic_myaddr[4], ic.ic_myaddr[5]);
        snprintf(lastMac, sizeof(lastMac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 ic.ic_wcl_mac_last[0], ic.ic_wcl_mac_last[1], ic.ic_wcl_mac_last[2],
                 ic.ic_wcl_mac_last[3], ic.ic_wcl_mac_last[4], ic.ic_wcl_mac_last[5]);
        publishString(service, "ath10k-host-mac", hostMac);
        publishString(service, "ath10k-wcl-mac-last", lastMac);
    }
    publishNumber(service, "ath10k-wcl-mac-requests", ic.ic_wcl_mac_requests);
    publishNumber(service, "ath10k-wcl-mac-pinned", ic.ic_wcl_mac_pinned);
    publishNumber(service, "ath10k-mac-reconfig-acks", macReconfigAcks);
    publishNumber(service, "ath10k-des-esslen", static_cast<UInt32>(ic.ic_des_esslen));
    publishNumber(service, "ath10k-if-flags", static_cast<UInt32>(ic.ic_if.if_flags));
    publishNumber(service, "ath10k-if-running",
                  (ic.ic_if.if_flags & IFF_RUNNING) ? 1 : 0);
    publishNumber(service, "ath10k-if-running-repairs", ifRunningRepairs);
    publishNumber(service, "ath10k-ic-flags", static_cast<UInt32>(ic.ic_flags));

    // M1d80：目标 BSS 取证 + net80211 信道统计。
    // 判读：AUTH 期间 join-target-beacons-auth 涨 → 我们确实在目标信道上听到它；
    //       此时仍无 join-target-auth-resp → 问题在发侧/AP，不是信道。
    publishNumber(service, "ath10k-join-target-frames", joinTargetFrames);
    publishNumber(service, "ath10k-join-target-frames-auth", joinTargetFramesAuth);
    publishNumber(service, "ath10k-join-target-beacons-auth", joinTargetBeaconsAuth);
    publishNumber(service, "ath10k-join-target-auth-resp", joinTargetAuthResp);
    publishNumber(service, "ath10k-join-target-chan", joinTargetChan);
    publishNumber(service, "ath10k-join-target-last-channel", joinTargetLastChannel);
    publishNumber(service, "ath10k-join-target-last-snr", joinTargetLastSnr);
    publishNumber(service, "ath10k-join-target-last-subtype", joinTargetLastSubtype);
    publishNumber(service, "ath10k-net80211-chanmismatch",
                  static_cast<UInt32>(ic.ic_stats.is_rx_chanmismatch));
    publishNumber(service, "ath10k-net80211-badchan",
                  static_cast<UInt32>(ic.ic_stats.is_rx_badchan));
    {
        char list[2048];
        UInt32 pos = 0;
        list[0] = 0;
        for (UInt32 i = 0; i < scanBssCount && i < 16; ++i) {
            const ScanBssEntry &e = scanBss[i];
            char ssid[36];
            sanitizeSsid(e.ssid, e.ssidLen, ssid, sizeof(ssid));
            char one[96];
            snprintf(one, sizeof(one), "%s|%02x:%02x:%02x:%02x:%02x:%02x|%u|%u",
                     ssid[0] ? ssid : "<hidden>",
                     e.mac[0], e.mac[1], e.mac[2], e.mac[3], e.mac[4], e.mac[5],
                     e.channel, e.snr);
            /* 每条单独发布，避免汇总串被特殊字符破坏后无法判读 */
            char key[32];
            snprintf(key, sizeof(key), "ath10k-scan-bss%u", i);
            publishString(service, key, one);

            const int written = snprintf(list + pos, sizeof(list) - pos, "%s%s",
                                         i ? " ; " : "", one);
            if (written <= 0 || (UInt32)written >= sizeof(list) - pos)
                break;
            pos += (UInt32)written;
        }
        publishString(service, "ath10k-scan-ssids", pos ? list : "(none)");
    }

    publishScan80211Properties();
}

void Ath10kHal::
emitDriverReady(bool force)
{
    if (driverReadySent && !force)
        return;
    if (!ic.ic_event_handler) {
        // AirportItlwm::start() 才装 handler；bring-up 有可能先跑完，
        // 这时先不发，等第一轮扫描结束时再补（两处都是 thread_call 上下文）。
        IOLog("Ath10kHal: DRIVER_READY postponed (no event handler yet)\n");
        return;
    }
    driverReadySent = true;
    // 生命周期事件必须在 workloop 之外发：WCL 自己会通过 command gate 派发
    ic.ic_event_handler(&ic, IEEE80211_EVT_DRIVER_READY, NULL);
    IOLog("Ath10kHal: IEEE80211_EVT_DRIVER_READY emitted (force=%d)\n", (int)force);
}

void Ath10kHal::
publishScan80211Properties()
{
    IOService *service = OSDynamicCast(IOService, getController());
    if (!service)
        return;

    publishNumber(service, "ath10k-net80211-state", ic.ic_state);
    publishNumber(service, "ath10k-net80211-opmode", ic.ic_opmode);
    publishNumber(service, "ath10k-net80211-nodes", ic.ic_nnodes);
    publishNumber(service, "ath10k-scan-rounds", scanRounds);
    publishNumber(service, "ath10k-scan-feed-attempts", scanFeedAttempts);
    publishNumber(service, "ath10k-scan-feed-ok", scanFeedOk);
    publishNumber(service, "ath10k-scan-feed-skipped", scanFeedSkipped);
    publishNumber(service, "ath10k-scan-stage-overflow", scanStageOverflow);
    publishNumber(service, "ath10k-scan-nodes", scanNodes);
    publishNumber(service, "ath10k-scan-done-events", scanDoneEvents);
    publishNumber(service, "ath10k-scan-watchdog-done", scanWatchdogDone);
    publishNumber(service, "ath10k-join-state-watchdog-resets", joinStateWatchdogResets);
    publishNumber(service, "ath10k-run-key-watchdog-resets", runKeyWatchdogResets);
    publishNumber(service, "ath10k-scan-disabled", scanDisabled ? 1 : 0);
    publishNumber(service, "ath10k-scan-self-fused", scanSelfFused ? 1 : 0);
    publishNumber(service, "ath10k-scan-tick", scanTickCount);
    publishNumber(service, "ath10k-scan-next-allowed-tick", scanNextAllowedTick);
    publishNumber(service, "ath10k-scan-fail-streak", scanFailStreak);
    publishNumber(service, "ath10k-scan-request-seen", scanBudget.seen ? 1 : 0);
    publishNumber(service, "ath10k-scan-request-rounds", scanBudget.rounds);
    // M1d133：请求代次与复位次数。连续点选时应持续增长，rounds 不应卡在 2。
    publishNumber(service, "ath10k-scan-request-gen", scanBudget.observedGeneration);
    publishNumber(service, "ath10k-scan-request-gen-resets", scanBudget.resets);
    publishNumber(service, "ath10k-scan-round-start-tick", scanRoundStartTick);
    publishNumber(service, "ath10k-scan-grace-ticks", kScanGraceTicks);
    publishString(service, "ath10k-scan-feed-status",
                  scanFeedStatus ? scanFeedStatus : "unknown");
}

// ---------------------------------------------------------------------------
// 异步 bring-up：把整条固件链路移出 attach() 的同步上下文
// ---------------------------------------------------------------------------
void Ath10kHal::
bringUpCallEntry(thread_call_param_t param0, thread_call_param_t)
{
    auto *self = static_cast<Ath10kHal *>(param0);
    if (self)
        self->runBringUp();
}

void Ath10kHal::
runBringUp()
{
    bringUpRunning = true;
    IOLog("Ath10kHal: bring-up thread begin\n");

    // M1-d 事后修正（2026-11-18 开机卡死事件）：
    // attach() 立刻 queueBringUp() 会让本线程在**开机瞬间**做冷复位、PCIe 配置空间
    // 读写与固件探测，正好与 IONVMeController::start() 抢 PCIe 资源；
    // 真机上表现为开机停在 AppleNvme 断言处。把这段时间窗让开。
    // ath10k_bringup_delay=0 可恢复原行为（对照用）。
    {
        int delayMs = 30000; // refport safety: 拉长到 30s，避开开机 NVMe/PCIe 竞争
        if (PE_parse_boot_argn("ath10k_bringup_delay", &delayMs, sizeof(delayMs)) &&
            delayMs >= 0)
            ;
        if (delayMs > 0) {
            IOLog("Ath10kHal: bring-up deferred %d ms (avoid boot-time PCIe contention)\n",
                  delayMs);
            IOSleep(static_cast<UInt32>(delayMs));
        }
    }

    // WCL 生命周期第一步：原生驱动（iwn/iwm/iwx）在 init 一开始都会发这条，
    // WCL 据此向系统 post ResetInterface(0) = resetInterfacesBegin。
    // 我们原先只发 DRIVER_READY，系统侧很可能因此不认为接口完成过一次复位，
    // 表现为：菜单能列出网络，但点选后**根本不下发连接请求**（M1-d 真机现象）。
    if (ic.ic_event_handler) {
        ic.ic_event_handler(&ic, IEEE80211_EVT_DRIVER_RESET_BEGIN, NULL);
        IOLog("Ath10kHal: IEEE80211_EVT_DRIVER_RESET_BEGIN emitted\n");
    }

    if (!shuttingDown) {
        probeHardware();
        publishHardwareProperties();
    }

    bringUpRunning = false;

    // publishHardwareProperties 是在 bring-up 运行期间调用的，
    // 那时 bringUpRunning 必然为 1；这里单独发布最终完成标志。
    IOEthernetController *ctrl = getController();
    if (ctrl) {
        OSNumber *done = OSNumber::withNumber((unsigned long long)1, 64);
        if (done) {
            ctrl->setProperty("ath10k-bringup-done", done);
            done->release();
        }
        OSNumber *running = OSNumber::withNumber((unsigned long long)0, 64);
        if (running) {
            ctrl->setProperty("ath10k-bringup-running", running);
            running->release();
        }
    }

    IOLog("Ath10kHal: bring-up thread end status=%s\n",
          hardwareStatus ? hardwareStatus : "unknown");
}

// ---------------------------------------------------------------------------
// M0.1c-2：热复位
// ---------------------------------------------------------------------------
bool Ath10kHal::
maskTargetIRQsForWarmReset()
{
    bool ok = true;
    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        const auto &cfg = Ath10k::kCEHostConfig[ceId];
        if (cfg.poll)
            continue; // Linux ath10k_ce_disable_interrupt() 跳过 polling CE

        const UInt32 base = Ath10k::ceBaseAddress(ceId);
        UInt32 hostIE = 0xffffffffu;
        UInt32 miscIE = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCEHostIE, hostIE) ||
            !regs.read32(base + Ath10k::kCEMiscIE, miscIE)) {
            ok = false;
            continue;
        }
        ok &= regs.write32(base + Ath10k::kCEHostIE,
                           hostIE & ~Ath10k::kCEHostInterruptMask);
        ok &= regs.write32(base + Ath10k::kCEMiscIE,
                           miscIE & ~Ath10k::kCEMiscErrorMask);
    }
    IOLog("Ath10kHal: warm reset IRQ mask %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool Ath10kHal::
warmResetSI0()
{
    const UInt32 offset = Ath10k::socResetControlOffset(Ath10k::kQca6174RegisterLayout);
    UInt32 val = 0xffffffffu;
    if (!regs.read32(offset, val))
        return false;

    bool ok = true;
    ok &= regs.write32(offset, val | Ath10k::kSocResetControlSI0ResetMask);
    UInt32 flush = 0xffffffffu;
    ok &= regs.read32(offset, flush);
    IOSleep(Ath10k::kWarmResetDelayMs);
    ok &= regs.read32(offset, val);
    ok &= regs.write32(offset, val & ~Ath10k::kSocResetControlSI0ResetMask);
    ok &= regs.read32(offset, flush);
    IOSleep(Ath10k::kWarmResetDelayMs);

    IOLog("Ath10kHal: warm reset SI0 %s control=0x%08x\n", ok ? "PASS" : "FAIL", flush);
    return ok;
}

bool Ath10kHal::
warmResetCPU(const char *stage)
{
    const auto &layout = Ath10k::kQca6174RegisterLayout;
    const UInt32 resetOffset = Ath10k::socResetControlOffset(layout);
    UInt32 val = 0xffffffffu;

    if (!regs.write32(layout.fwIndicatorAddress, 0) || !regs.read32(resetOffset, val)) {
        IOLog("Ath10kHal: warm reset CPU %s ERROR prepare\n", stage);
        return false;
    }

    const UInt32 requested = val | Ath10k::kSocResetControlCPUWarmMask;
    const bool ok = regs.write32(resetOffset, requested);
    IOLog("Ath10kHal: warm reset CPU %s %s control 0x%08x -> 0x%08x\n",
          stage, ok ? "asserted" : "FAIL", val, requested);
    return ok;
}

bool Ath10kHal::
warmResetClearLF()
{
    const UInt32 offset = Ath10k::socLFTimerControl0Offset(Ath10k::kQca6174RegisterLayout);
    UInt32 before = 0xffffffffu;
    UInt32 after  = 0xffffffffu;

    bool ok = regs.read32(offset, before);
    if (ok)
        ok &= regs.write32(offset, before & ~Ath10k::kSocLFTimerEnableMask);
    if (ok)
        ok &= regs.read32(offset, after);

    const bool cleared = ok && (after & Ath10k::kSocLFTimerEnableMask) == 0;
    IOLog("Ath10kHal: warm reset LF timer %s 0x%08x -> 0x%08x\n",
          cleared ? "PASS" : "FAIL", before, after);
    return cleared;
}

bool Ath10kHal::
warmResetCE()
{
    const UInt32 offset = Ath10k::socResetControlOffset(Ath10k::kQca6174RegisterLayout);
    UInt32 val = 0xffffffffu;
    if (!regs.read32(offset, val))
        return false;

    if (!regs.write32(offset, val | Ath10k::kSocResetControlCEResetMask))
        return false;
    IOSleep(Ath10k::kWarmResetDelayMs);
    if (!regs.write32(offset, val & ~Ath10k::kSocResetControlCEResetMask))
        return false;

    IOLog("Ath10kHal: warm reset CE done value=0x%08x\n",
          val & ~Ath10k::kSocResetControlCEResetMask);
    return true;
}

bool Ath10kHal::
waitForTargetInit(UInt32 &elapsedMs, UInt32 &indicator)
{
    const UInt32 offset = Ath10k::kQca6174RegisterLayout.fwIndicatorAddress;
    UInt32 value = 0xffffffffu;
    UInt32 elapsed = 0;

    elapsedMs = 0;
    indicator = 0xffffffffu;

    if (!regs.read32(offset, value)) {
        IOLog("Ath10kHal: target-init ERROR FW_INDICATOR unreadable\n");
        return false;
    }
    IOLog("Ath10kHal: target-init begin FW_INDICATOR=0x%08x timeout=%u ms\n",
          value, Ath10k::kTargetInitTimeoutMs);

    bool ready = false;
    while (elapsed <= Ath10k::kTargetInitTimeoutMs) {
        if (!regs.read32(offset, value)) {
            IOLog("Ath10kHal: target-init ERROR MMIO read failed\n");
            break;
        }
        indicator = value;

        if (value != 0xffffffffu) {
            if (value & Ath10k::kFwIndicatorEventPending) {
                IOLog("Ath10kHal: target-init ERROR event-pending 0x%08x elapsed=%u ms\n",
                      value, elapsed);
                break;
            }
            if (value & Ath10k::kFwIndicatorInitialized) {
                ready = true;
                break;
            }
        }

        if (elapsed == Ath10k::kTargetInitTimeoutMs)
            break;

        // Linux 的 INTx target/BAR 初始化竞争规避：bootstrap 轮询期间保持中断屏蔽
        if (value != 0xffffffffu) {
            const UInt32 mask = Ath10k::kPCIeIntrFirmwareMask | Ath10k::kPCIeIntrCEMaskAll;
            const UInt32 enable = Ath10k::socCoreOffset(Ath10k::kQca6174RegisterLayout,
                                                       Ath10k::kPCIeIntrEnableAddress);
            UInt32 flush = 0;
            if (!regs.write32(enable, mask) || !regs.read32(enable, flush) || flush != mask)
                break;
        }

        IOSleep(Ath10k::kTargetInitPollMs);
        elapsed += Ath10k::kTargetInitPollMs;
        if (elapsed > Ath10k::kTargetInitTimeoutMs)
            elapsed = Ath10k::kTargetInitTimeoutMs;
    }

    // 离开时保持中断屏蔽并清除挂起位
    {
        UInt32 flush = 0;
        const auto &l = Ath10k::kQca6174RegisterLayout;
        regs.write32(Ath10k::socCoreOffset(l, Ath10k::kPCIeIntrEnableAddress), 0);
        regs.write32(Ath10k::socCoreOffset(l, Ath10k::kPCIeIntrClearAddress),
                     Ath10k::kPCIeIntrFirmwareMask | Ath10k::kPCIeIntrCEMaskAll);
        regs.read32(Ath10k::socCoreOffset(l, Ath10k::kPCIeIntrEnableAddress), flush);
    }

    elapsedMs = elapsed;
    IOLog("Ath10kHal: target-init %s indicator=0x%08x elapsed=%u ms\n",
          ready ? "READY" : "TIMEOUT", indicator, elapsed);
    return ready;
}

bool Ath10kHal::
warmResetTarget()
{
    warmResetDone = false;
    warmSI0Ok = warmCPU1Ok = warmCPU2Ok = warmLFok = warmCEok = false;
    warmInit1Ms = warmInit2Ms = 0;
    warmIndicator1 = warmIndicator2 = 0xffffffffu;
    postWarmChipId = 0xffffffffu;
    chipStableAfterWarm = false;
    cePipeInitPassCount = 0;

    const UInt32 resetOffset = Ath10k::socResetControlOffset(Ath10k::kQca6174RegisterLayout);
    regs.read32(resetOffset, warmResetControlBefore);
    IOLog("Ath10kHal: warm reset begin control=0x%08x\n", warmResetControlBefore);

    if (!maskTargetIRQsForWarmReset())
        return false;

    warmSI0Ok = warmResetSI0();
    if (!warmSI0Ok)
        return false;

    warmCPU1Ok = warmResetCPU("pass1");
    if (!warmCPU1Ok)
        return false;

    if (!initCopyEnginePipes("warm-pass1"))
        return false;

    // 第一次 target-init 仅记录，Linux 同样忽略其返回值
    const bool init1 = waitForTargetInit(warmInit1Ms, warmIndicator1);
    IOLog("Ath10kHal: warm reset first target-init %s indicator=0x%08x elapsed=%u ms\n",
          init1 ? "READY" : "FAILED", warmIndicator1, warmInit1Ms);

    warmLFok = warmResetClearLF();
    if (!warmLFok) {
        deinitCopyEnginePipes("warm-lf-failure");
        return false;
    }

    warmCEok = warmResetCE();
    if (!warmCEok) {
        deinitCopyEnginePipes("warm-ce-failure");
        return false;
    }

    warmCPU2Ok = warmResetCPU("pass2");
    if (!warmCPU2Ok) {
        deinitCopyEnginePipes("warm-cpu2-failure");
        return false;
    }

    if (!initCopyEnginePipes("warm-pass2"))
        return false;

    const bool init2 = waitForTargetInit(warmInit2Ms, warmIndicator2);

    regs.read32(resetOffset, warmResetControlAfter);
    regs.read32(Ath10k::chipIdOffset(Ath10k::kQca6174RegisterLayout), postWarmChipId);

    const UInt8 rev = Ath10k::chipRevision(postWarmChipId);
    chipStableAfterWarm = (hwCandidate != nullptr) &&
                          postWarmChipId != 0xffffffffu &&
                          rev == hwCandidate->chipRevision;

    warmResetDone = init2 && chipStableAfterWarm && cePipeInitPassCount >= 2;

    IOLog("Ath10kHal: warm reset %s second-init=%s indicator=0x%08x elapsed=%u ms post-chip=0x%08x rev=%u ce-passes=%u\n",
          warmResetDone ? "COMPLETE" : "FAILED",
          init2 ? "READY" : "FAILED", warmIndicator2, warmInit2Ms,
          postWarmChipId, rev, cePipeInitPassCount);
    return warmResetDone;
}

// ---------------------------------------------------------------------------
// 硬件探测主流程（M0.1a + M0.1b + M0.1c-1/2）
//
// 完整顺序：
//   1) PCI 标识 → 2) BAR0 映射 → 3) 关 ASPM
//   4) 读 chip-id（预期哨兵）→ 5) wake → 6) 冷复位 → 7) wake → 8) 读 chip-id
//   9) 匹配硬件候选 → 10) 分配全部 CE ring
//   11) 热复位（内部两遍 CE 管道编程）
//   12) 复位后重新唤醒 → 13) CE 管道最终编程与校验
//   14) 收尾：释放 SOC_WAKE、恢复 ASPM
// ---------------------------------------------------------------------------
bool Ath10kHal::
probeHardware()
{
    hardwareProbed  = false;
    hardwareStatus  = "not-started";
    chipId          = 0xffffffffu;
    chipRevision    = 0xff;
    hwCandidate     = nullptr;
    chipIdAttempts  = 0;
    pciDeviceId     = 0;

    if (!pciNub) {
        hardwareStatus = "no-pci-device";
        IOLog("Ath10kHal: probeHardware ERROR no PCI device\n");
        return false;
    }

    // 1) PCI 标识
    const UInt16 vendor    = pciNub->configRead16(kIOPCIConfigVendorID);
    const UInt16 device    = pciNub->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subsysVen = pciNub->configRead16(kPCICfgSubsystemVen);
    const UInt16 subsysDev = pciNub->configRead16(kPCICfgSubsystemId);
    pciDeviceId    = device;
    pciSubVendorId = subsysVen;
    pciSubDeviceId = subsysDev;
    IOLog("Ath10kHal: PCI %04x:%04x subsystem %04x:%04x\n",
          vendor, device, subsysVen, subsysDev);

    if (!Ath10k::isSupportedDevice(vendor, device)) {
        hardwareStatus = "unsupported-pci-device";
        IOLog("Ath10kHal: probeHardware ERROR unsupported PCI device\n");
        return false;
    }

    // 2) BAR0 映射
    bar0Map = pciNub->mapDeviceMemoryWithRegister(0x10 /* BAR0 */);
    if (!bar0Map) {
        hardwareStatus = "bar0-map-failed";
        IOLog("Ath10kHal: probeHardware ERROR BAR0 map failed\n");
        return false;
    }

    const UInt64 barLength = bar0Map->getLength();
    regs.attach(reinterpret_cast<volatile UInt8 *>(bar0Map->getVirtualAddress()),
                barLength);
    IOLog("Ath10kHal: BAR0 mapped length=0x%llx\n", (unsigned long long)barLength);

    if (!regs.attached()) {
        hardwareStatus = "bar0-too-small";
        IOLog("Ath10kHal: probeHardware ERROR BAR0 too small\n");
        return false;
    }

    // 3) 关闭 ASPM，稳定后续复位与传输窗口
    disableASPM();

    // 4) 第一次读芯片 ID（复位前，通常为哨兵）
    UInt32 id = 0xffffffffu;
    bool readOk = readChipIdValue(id);
    chipIdAttempts++;
    IOLog("Ath10kHal: chip-id attempt#%u raw=0x%08x read=%s\n",
          chipIdAttempts, id, readOk ? "ok" : "fail");

    if (readOk && !isChipIdSentinel(id)) {
        chipId = id;
    } else {
        // 5~8) 唤醒 → 冷复位 → 再唤醒 → 重读
        if (!wakeTarget()) {
            hardwareStatus = "wake-failed";
            IOLog("Ath10kHal: probeHardware wake failed\n");
            goto finish;
        }
        if (!coldResetTarget()) {
            hardwareStatus = "cold-reset-failed";
            IOLog("Ath10kHal: probeHardware cold reset failed\n");
            goto finish;
        }
        if (!wakeTarget()) {
            hardwareStatus = "rewake-failed";
            IOLog("Ath10kHal: probeHardware re-wake failed\n");
            goto finish;
        }

        readOk = readChipIdValue(id);
        chipIdAttempts++;
        IOLog("Ath10kHal: chip-id attempt#%u (post-reset) raw=0x%08x read=%s\n",
              chipIdAttempts, id, readOk ? "ok" : "fail");

        if (readOk && !isChipIdSentinel(id))
            chipId = id;
    }

    if (!readOk) {
        hardwareStatus = "chip-id-read-failed";
        IOLog("Ath10kHal: probeHardware ERROR chip-id unreadable\n");
        goto finish;
    }
    if (isChipIdSentinel(chipId)) {
        hardwareStatus = "chip-id-invalid";
        IOLog("Ath10kHal: probeHardware chip-id still invalid (0x%08x)\n", chipId);
        goto finish;
    }

    // 9) 匹配硬件候选
    chipRevision = Ath10k::chipRevision(chipId);
    hwCandidate  = Ath10k::findCandidate(device, chipRevision);
    IOLog("Ath10kHal: SOC_CHIP_ID=0x%08x chip-rev=%u\n", chipId, chipRevision);

    if (!hwCandidate) {
        hardwareStatus = "unsupported-chip-revision";
        IOLog("Ath10kHal: chip revision %u not supported for device %04x\n",
              chipRevision, device);
        goto finish;
    }

    IOLog("Ath10kHal: matched candidate target=%s firmware=%s cpu=%u\n",
          hwCandidate->targetRevision, hwCandidate->firmwareDirectory,
          hwCandidate->targetCpuFrequencyHz);

    // 10) 分配全部 CE ring
    if (!allocateCERings()) {
        hardwareStatus = "ce-ring-failed";
        goto finish;
    }

    // 11) 热复位（内部含两遍 CE 管道编程）
    if (!warmResetTarget()) {
        hardwareStatus = "warm-reset-failed";
        goto finish;
    }

    // 12) 热复位会清掉 SOC_WAKE，需要重新唤醒
    if (!wakeTarget()) {
        hardwareStatus = "post-warm-wake-failed";
        goto finish;
    }

    // 13) 复位后 CE 管道最终编程与校验
    if (!initCopyEnginePipes("post-chip-reset")) {
        hardwareStatus = "ce-pipe-program-failed";
        deinitCopyEnginePipes("post-chip-reset-failure");
        goto finish;
    }

    // 14) CE7 诊断通道：只读发现 target 的 CE 配置地址
    if (!runCE7DiagnosticRead()) {
        hardwareStatus = "ce7-discovery-failed";
        goto finish;
    }

    // 15) init_config：把 CE 管道表与 service map 写入 target
    if (!runCE7InitConfig()) {
        hardwareStatus = "init-config-failed";
        goto finish;
    }

    // 16) 唤醒 target CPU，进入 BMI 阶段
    if (!wakeTargetCPUForBMI()) {
        hardwareStatus = "cpu-wake-failed";
        goto finish;
    }

    // 17) BMI_GET_TARGET_INFO —— M0.1c-1 的终点
    if (!runBMIGetTargetInfo()) {
        hardwareStatus = "bmi-get-target-info-failed";
        goto finish;
    }

    // 18) 前置探测：读 Host Interest 关键字段
    if (!runBMIBoardPrerequisiteProbe()) {
        hardwareStatus = "bmi-prereq-failed";
        goto finish;
    }

    // 19) 176 MHz PLL（仅 hw1.1 档）
    if (!configureTargetPLL()) {
        hardwareStatus = "pll-failed";
        goto finish;
    }

    // 20) Boot Host Interest 五字写入
    if (!configureBootHostInterest()) {
        hardwareStatus = "boot-hi-failed";
        goto finish;
    }

    // 21) 选择 board/firmware payload（按精确 subsystem ID + chip revision）
    payloadProfile = &Ath10kPayload::selectProfile(Ath10k::kAtherosVendor,
                                                   pciDeviceId,
                                                   pciSubVendorId,
                                                   pciSubDeviceId,
                                                   chipRevision);
    payloadSelected = (payloadProfile != nullptr) && payloadProfile->available;
    IOLog("Ath10kHal: payload select %04x:%04x sub %04x:%04x chip %u -> %s\n",
          Ath10k::kAtherosVendor, pciDeviceId, pciSubVendorId, pciSubDeviceId,
          chipRevision, payloadSelected ? payloadProfile->kBoardKey : "unavailable");

    if (!payloadSelected) {
        hardwareStatus = "payload-unavailable";
        goto finish;
    }

    // 22) board data 上传 + 回读校验（非破坏性里程碑）
    if (!runBMIBoardUpload()) {
        hardwareStatus = "board-upload-failed";
        goto finish;
    }
    boardUploadOk = true;

    // 23) OTP 下载 + BMI_EXECUTE（校准数据，OTP 必须早于固件）
    if (!runBMIOtp()) {
        hardwareStatus = "otp-failed";
        goto finish;
    }

    // 24) WLAN 固件下载 + 6 段回读校验
    if (!runBMIFirmwareDownload()) {
        hardwareStatus = "firmware-download-failed";
        goto finish;
    }

    // 25) Boot HI 收尾（关 UART + 终检）
    if (!finishBootHostInterest()) {
        hardwareStatus = "boot-hi-finish-failed";
        goto finish;
    }

    // 26) CE1 挂 2048 B RX 描述符，准备接收固件的第一个 HTC 包
    if (!prepareHTCReadyReceive()) {
        hardwareStatus = "htc-rx-arm-failed";
        goto finish;
    }

    // 27) BMI_DONE —— 单向不可逆，之后 BMI 永久关闭
    if (!bmiSendDone()) {
        hardwareStatus = "bmi-done-failed";
        goto finish;
    }

    // 28) 等待并校验 HTC READY
    if (!waitForHTCReady()) {
        hardwareStatus = "htc-ready-failed";
        goto finish;
    }

    // 29) HTC 服务建立（HTT + WMI）
    if (!runHTCServiceSetup()) {
        hardwareStatus = "htc-service-failed";
        goto finish;
    }

    // 30) WMI bootstrap：SETUP_COMPLETE → SERVICE_AVAILABLE(3) → SERVICE_READY(1)
    if (!runWMIBootstrap()) {
        hardwareStatus = "wmi-bootstrap-failed";
        goto finish;
    }

    // 31) WMI INIT + host memory → READY(2)（带真实 MAC）
    if (!runWMIInit()) {
        hardwareStatus = "wmi-init-failed";
        goto finish;
    }

    // 32) vdev create（STA）—— 必须在 HTT 之前
    if (!runWMIVdevCreate()) {
        hardwareStatus = "wmi-vdev-failed";
        goto finish;
    }

    // 33) WMI ECHO 屏障 + HTT 服务建立
    //
    // 参考实现 Ath10kRxSetup.hpp 的 6 个 stage，顺序不可颠倒：
    //   stage 0 VDEV_CREATE（上面刚做完）
    //   stage 1 WMI 0x5002
    //   stage 2 WMI ECHO 0x1d001（等回复，作为屏障）
    //   stage 3 HTT VERSION_REQ
    //   stage 4 HTT RX_RING_CFG
    //   stage 5 HTT AGGR_CFG
    // 真机 M1d66 把 HTT 放在 vdev 之前，固件不回 version → RX 环无效 →
    // 关联响应收不到（rx-indications 恒为 0）。
    runWMIEchoBarrier();
    if (!runHTTRxSetup())
        IOLog("Ath10kHal: HTT RX setup 未完成 status=%s\n",
              httSetupStatus ? httSetupStatus : "unknown");

    hardwareStatus = "wmi-ready";
    IOLog("Ath10kHal: M1-b2 complete — firmware running chip=0x%08x rev=%u ce-passes=%u htc-credits=%u endpoints=%u wmi-credits=%u/%u wmi-seq=%u\n",
          postWarmChipId, chipRevision, cePipeInitPassCount,
          htcReady.credits, htcReady.maxEndpoints,
          wmiCredits.available, wmiCredits.total, wmiSeq);

    // 34) M1-c3：PDEV 参数 + 信道表是扫描前置；真正的 START_SCAN 交给
    //     net80211 的 SCAN 状态（ath_newstate → thread_call），
    //     这样系统每次请求扫描都会重新走一遍，而不是只有开机那一次。
    if (!runWMIPdevSetup() || !runWMIScanSetup()) {
        IOLog("Ath10kHal: M1-c3 scan setup incomplete pdev=%s scan=%s\n",
              pdevSetupStatus ? pdevSetupStatus : "unknown",
              scanStatus ? scanStatus : "unknown");
    }

    // 固件已就绪：net80211 侧的 IFF_RUNNING 语义等同"驱动可用"
    // （iwx 也在 iwx_init 结尾置位）。WCL 的 beginWCLScan 第一道门就是它。
    ic.ic_ac.ac_if.if_flags |= IFF_RUNNING;

    // 让 net80211 进入 SCAN 状态：内部只做状态切换并排队扫描
    if (ic.ic_newstate) {
        const int stateError = ic.ic_newstate(&ic, IEEE80211_S_SCAN, -1);
        if (stateError)
            IOLog("Ath10kHal: M1-c3 SCAN state request failed err=%d\n", stateError);
    }

    // 告诉 WCL：驱动已就绪（iwx 在 iwx_init 结束时做同样的事）。
    // 没有这一条，系统侧不会认为网卡可用，也就不会发起扫描请求。
    emitDriverReady();

finish:
    // 固件已跑起来时**不能**释放 SOC_WAKE / 恢复 ASPM：
    // Linux ath10k 是 power_up 断言后一直保持到 power_down。
    // 提前释放会让 SOC 空闲后睡眠，之后 CE 寄存器全部读回 0xDEADBEEF
    // （M1-c3 r2 真机就是这样失败的；见 docs/13）。
    if (wmiVdevOk) {
        IOLog("Ath10kHal: keeping SOC_WAKE asserted + ASPM disabled (firmware running)\n");
        targetAwake = true;
    } else {
        releaseTargetWake();
        restoreASPM();
        targetAwake = false;
    }
    hardwareProbed = true;
    // 整条链路的结果必须在这里统一发布一次：只靠进入 bring-up 时的那次发布，
    // ioreg 里会一直是 "not-started" 和空值（M1-c3 排查时发现的老问题）。
    publishHardwareProperties();
    return true;
}

void Ath10kHal::
publishHardwareProperties()
{
    IOService *service = OSDynamicCast(IOService, getController());
    if (!service) {
        IOLog("Ath10kHal: publishHardwareProperties skipped (no controller)\n");
        return;
    }

    publishString(service, "ath10k-hardware-status",
                  hardwareStatus ? hardwareStatus : "unknown");
    publishNumber(service, "ath10k-chip-id", chipId);
    publishHex32(service, "ath10k-chip-id-hex", chipId);
    publishNumber(service, "ath10k-chip-revision", chipRevision);
    publishNumber(service, "ath10k-bar0-length", bar0Map ? bar0Map->getLength() : 0);
    publishNumber(service, "ath10k-hw-probed", hardwareProbed ? 1 : 0);
    publishNumber(service, "ath10k-chip-id-attempts", chipIdAttempts);

    // M0.1b 唤醒/复位诊断
    publishNumber(service, "ath10k-aspm-disabled", aspmDisabled ? 1 : 0);
    publishNumber(service, "ath10k-wake-ok", wakeSucceeded ? 1 : 0);
    publishNumber(service, "ath10k-wake-asserted", wakeAsserted ? 1 : 0);
    publishNumber(service, "ath10k-target-awake", targetAwake ? 1 : 0);
    publishNumber(service, "ath10k-wake-retries", wakeRetries);
    publishHex32(service, "ath10k-last-rtc-state", lastRtcState);
    publishNumber(service, "ath10k-last-rtc-readable", lastRtcReadable ? 1 : 0);
    publishNumber(service, "ath10k-wake-delay-us", wakeDelayUs);
    publishHex32(service, "ath10k-rtc-state-before", rtcStateBefore);
    publishHex32(service, "ath10k-rtc-state-after", rtcStateAfter);
    publishNumber(service, "ath10k-cold-reset-done", coldResetDone ? 1 : 0);
    publishHex32(service, "ath10k-global-reset-before", globalResetBefore);
    publishHex32(service, "ath10k-global-reset-after", globalResetAfter);
    publishHex32(service, "ath10k-pcie-link-control-before", pcieLinkControlBefore);
    publishHex32(service, "ath10k-pcie-link-control-after", pcieLinkControlAfter);

    // M0.1c-1 CE ring 状态
    publishNumber(service, "ath10k-ce-rings-ok", ringsAllocated ? 1 : 0);
    publishString(service, "ath10k-ce-rings-failure", ringsFailure ? ringsFailure : "unknown");
    publishNumber(service, "ath10k-ce-configured", ceConfiguredCount);
    publishNumber(service, "ath10k-ce-verified", ceVerifiedCount);
    publishNumber(service, "ath10k-ce-pipe-passes", cePipeInitPassCount);

    for (UInt32 ceId = 0; ceId < Ath10k::kCECount; ++ceId) {
        if (!ceSrcRings[ceId].allocated() && !ceDstRings[ceId].allocated())
            continue;
        char key[48];
        snprintf(key, sizeof(key), "ath10k-ce%u-src-entries", ceId);
        publishNumber(service, key, ceSrcRings[ceId].entries());
        snprintf(key, sizeof(key), "ath10k-ce%u-src-dma", ceId);
        publishHex32(service, key, ceSrcRings[ceId].dmaAddress32());
        snprintf(key, sizeof(key), "ath10k-ce%u-dst-entries", ceId);
        publishNumber(service, key, ceDstRings[ceId].entries());
        snprintf(key, sizeof(key), "ath10k-ce%u-dst-dma", ceId);
        publishHex32(service, key, ceDstRings[ceId].dmaAddress32());
    }

    // M0.1c-2 热复位诊断
    publishNumber(service, "ath10k-warm-reset-ok", warmResetDone ? 1 : 0);
    publishHex32(service, "ath10k-warm-control-before", warmResetControlBefore);
    publishHex32(service, "ath10k-warm-control-after", warmResetControlAfter);
    publishNumber(service, "ath10k-warm-init1-ms", warmInit1Ms);
    publishNumber(service, "ath10k-warm-init2-ms", warmInit2Ms);
    publishHex32(service, "ath10k-warm-indicator1", warmIndicator1);
    publishHex32(service, "ath10k-warm-indicator2", warmIndicator2);
    publishHex32(service, "ath10k-post-warm-chip-id", postWarmChipId);
    publishNumber(service, "ath10k-chip-stable", chipStableAfterWarm ? 1 : 0);

    // M0.1c-3 CE7 诊断通道
    publishNumber(service, "ath10k-ce7-ok", ceDiagOk ? 1 : 0);
    publishNumber(service, "ath10k-ce7-poisoned", ceDiagPoisoned ? 1 : 0);
    publishNumber(service, "ath10k-ce7-transactions", ceDiagTransactions);
    publishHex32(service, "ath10k-ce7-core-ctrl", ceDiagCoreCtrl);
    publishHex32(service, "ath10k-pcie-state-addr", ceDiagPCIeStateAddress);
    publishHex32(service, "ath10k-pipe-cfg-addr", ceDiagPipeCfgAddress);
    publishHex32(service, "ath10k-svc-map-addr", ceDiagServiceMapAddress);
    publishHex32(service, "ath10k-config-flags", ceDiagConfigFlags);

    // M0.1c-4 init_config
    publishNumber(service, "ath10k-init-config-ok", initConfigOk ? 1 : 0);
    publishNumber(service, "ath10k-init-config-banks", initConfigBanks);
    publishHex32(service, "ath10k-init-flags-orig", initConfigOrigFlags);
    publishHex32(service, "ath10k-init-flags-new", initConfigNewFlags);
    publishHex32(service, "ath10k-init-early-alloc-orig", initConfigOrigEarlyAlloc);
    publishHex32(service, "ath10k-init-early-alloc-new", initConfigNewEarlyAlloc);
    publishHex32(service, "ath10k-init-flag2-orig", initConfigOrigFlag2);
    publishHex32(service, "ath10k-init-flag2-new", initConfigNewFlag2);

    // M0.1c-5 CPU 唤醒与 BMI
    publishNumber(service, "ath10k-cpu-woken", cpuWoken ? 1 : 0);
    publishHex32(service, "ath10k-core-ctrl-before-wake", coreCtrlBeforeWake);
    publishHex32(service, "ath10k-core-ctrl-after-wake", coreCtrlAfterWake);
    publishNumber(service, "ath10k-bmi-ok", bmiOk ? 1 : 0);
    publishNumber(service, "ath10k-bmi-length", bmiTargetLength);
    publishNumber(service, "ath10k-bmi-type", bmiTargetType);
    publishHex32(service, "ath10k-bmi-version", bmiTargetVersion);
    publishNumber(service, "ath10k-bmi-uncertain", bmiTransferUncertain ? 1 : 0);
    publishNumber(service, "ath10k-bmi-timed-out", bmiTimedOut ? 1 : 0);

    // M0.1c-6 前置探测 / PLL / Boot HI
    publishNumber(service, "ath10k-bmi-prereq-ok", bmiPrereqOk ? 1 : 0);
    publishHex32(service, "ath10k-hi-board-data", hiBoardData);
    publishNumber(service, "ath10k-hi-board-init", hiBoardDataInit);
    publishHex32(service, "ath10k-hi-early-alloc", hiEarlyAlloc);
    publishHex32(service, "ath10k-hi-interconnect", hiInterconnect);
    publishHex32(service, "ath10k-hi-cald-data", hiCalData);
    publishNumber(service, "ath10k-pll-ok", pllOk ? 1 : 0);
    publishString(service, "ath10k-pll-status", pll.status ? pll.status : "unknown");
    publishNumber(service, "ath10k-pll-step", pll.step);
    publishNumber(service, "ath10k-boot-hi-ok", bootHIOk ? 1 : 0);
    publishHex32(service, "ath10k-boot-hi-option-before", bootHIOptionBefore);
    publishHex32(service, "ath10k-boot-hi-option-applied", bootHIOptionApplied);
    publishNumber(service, "ath10k-boot-hi-words", hiWordsWritten);

    // M0.1c-7 payload / board
    publishNumber(service, "ath10k-payload-selected", payloadSelected ? 1 : 0);
    publishString(service, "ath10k-payload-key",
                  payloadSelected ? payloadProfile->kBoardKey : "unavailable");
    publishString(service, "ath10k-payload-selection",
                  payloadSelected ? payloadProfile->kBoardSelection : "unavailable");
    publishString(service, "ath10k-payload-sha256",
                  payloadSelected ? payloadProfile->kBoardSHA256 : "unavailable");
    publishNumber(service, "ath10k-board-write-ok", boardWriteOk ? 1 : 0);
    publishNumber(service, "ath10k-board-verify-ok", boardVerifyOk ? 1 : 0);
    publishNumber(service, "ath10k-board-bytes", boardBytes);

    // M0.1c-8 OTP
    publishNumber(service, "ath10k-otp-download-ok", otpDownloadOk ? 1 : 0);
    publishNumber(service, "ath10k-otp-execute-ok", otpExecuteOk ? 1 : 0);
    publishNumber(service, "ath10k-otp-result-accepted", otpResultAccepted ? 1 : 0);
    publishHex32(service, "ath10k-otp-result", otpResult);
    publishNumber(service, "ath10k-otp-wire-bytes", otpWireBytesSent);
    publishNumber(service, "ath10k-otp-lz-commands", otpLZDataCommands);
    publishString(service, "ath10k-otp-status", otpStatus ? otpStatus : "unknown");
    publishNumber(service, "ath10k-bringup-running", bringUpRunning ? 1 : 0);

    // M0.1c-9 固件
    publishNumber(service, "ath10k-fw-download-ok", fwDownloadOk ? 1 : 0);
    publishNumber(service, "ath10k-fw-readback-ok", fwReadbackOk ? 1 : 0);
    publishNumber(service, "ath10k-fw-readback-bytes", fwReadbackBytes);
    publishNumber(service, "ath10k-fw-segments", fwVerifiedSegments);
    publishHex32(service, "ath10k-fw-failed-segment", fwFailedSegment);
    publishNumber(service, "ath10k-fw-wire-bytes", fwWireBytesSent);
    publishNumber(service, "ath10k-fw-lz-commands", fwLZDataCommands);
    publishHex32(service, "ath10k-fw-post-version", fwPostVersion);
    publishString(service, "ath10k-fw-status", fwStatus ? fwStatus : "unknown");

    // M0.1c-10 Boot HI 收尾 / BMI_DONE / HTC READY
    publishNumber(service, "ath10k-uart-disabled", uartDisabled ? 1 : 0);
    publishNumber(service, "ath10k-pre-done-verified", preDoneHIVerified ? 1 : 0);
    publishHex32(service, "ath10k-hi-option-after-download", bootHIOptionAfterDownload);
    publishNumber(service, "ath10k-bmi-closed", bmiClosed ? 1 : 0);
    publishNumber(service, "ath10k-bmi-done-sent", doneSent ? 1 : 0);
    publishNumber(service, "ath10k-htc-rx-posted", htcRxPosted ? 1 : 0);
    publishNumber(service, "ath10k-htc-ready-ok", htcReadyOk ? 1 : 0);
    publishNumber(service, "ath10k-htc-rx-bytes", htcRxBytes);
    publishNumber(service, "ath10k-htc-wait-ms", htcWaitMs);
    publishHex32(service, "ath10k-htc-fw-indicator", htcFwIndicator);
    publishNumber(service, "ath10k-htc-credits", htcReady.credits);
    publishNumber(service, "ath10k-htc-credit-size", htcReady.creditSize);
    publishNumber(service, "ath10k-htc-endpoints", htcReady.maxEndpoints);
    publishNumber(service, "ath10k-htc-version", htcReady.version);
    publishString(service, "ath10k-htc-status", htcStatus ? htcStatus : "unknown");
    publishString(service, "ath10k-htc-parse-error", htcParseError ? htcParseError : "none");

    // M1-a HTC 服务
    publishNumber(service, "ath10k-htc-services-ok", htcServicesOk ? 1 : 0);
    publishString(service, "ath10k-htc-service-status",
                  htcServiceStatus ? htcServiceStatus : "unknown");
    publishNumber(service, "ath10k-wmi-endpoint", wmiEndpoint);
    publishNumber(service, "ath10k-wmi-max-message", wmiMaxMessageSize);
    publishNumber(service, "ath10k-htt-endpoint", httEndpoint);
    publishNumber(service, "ath10k-htt-max-message", httMaxMessageSize);
    publishNumber(service, "ath10k-htc-ctrl-tx", htcCtrlTxCount);
    publishNumber(service, "ath10k-htc-ctrl-rx", htcCtrlRxCount);

    // M1-b1 WMI bootstrap
    publishNumber(service, "ath10k-setup-complete-sent", setupCompleteSent ? 1 : 0);
    publishNumber(service, "ath10k-wmi-service-ready", wmiServiceReady ? 1 : 0);
    publishString(service, "ath10k-wmi-status", wmiStatus ? wmiStatus : "unknown");
    publishString(service, "ath10k-wmi-parse-error", wmiParseError ? wmiParseError : "none");
    publishNumber(service, "ath10k-wmi-event-id", wmiEventId);
    publishNumber(service, "ath10k-wmi-rx-bytes", wmiRxBytes);
    publishNumber(service, "ath10k-wmi-wait-ms", wmiWaitMs);
    publishNumber(service, "ath10k-wmi-service-bits", wmiServiceBits);
    publishHex32(service, "ath10k-wmi-bitmap0", wmiServiceBitmap[0]);
    publishHex32(service, "ath10k-wmi-bitmap1", wmiServiceBitmap[1]);
    publishHex32(service, "ath10k-wmi-bitmap2", wmiServiceBitmap[2]);
    publishHex32(service, "ath10k-wmi-bitmap3", wmiServiceBitmap[3]);
    publishNumber(service, "ath10k-wmi-service-available", wmiServiceAvailable ? 1 : 0);
    publishNumber(service, "ath10k-wmi-svc-bitmap-present", wmiServiceBitmapPresent ? 1 : 0);
    publishHex32(service, "ath10k-wmi-svc-word0", wmiServiceBitmapFull[0]);
    publishHex32(service, "ath10k-wmi-svc-word1", wmiServiceBitmapFull[1]);
    publishHex32(service, "ath10k-wmi-svc-word2", wmiServiceBitmapFull[2]);
    publishHex32(service, "ath10k-wmi-svc-word3", wmiServiceBitmapFull[3]);
    publishHex32(service, "ath10k-wmi-fw-build", wmiFwBuild);
    publishHex32(service, "ath10k-wmi-abi0", wmiAbi[0]);
    publishHex32(service, "ath10k-wmi-abi2", wmiAbi[2]);
    publishHex32(service, "ath10k-wmi-abi3", wmiAbi[3]);
    publishNumber(service, "ath10k-wmi-rf-chains", wmiRfChains);
    publishNumber(service, "ath10k-wmi-memory-requests", wmiMemoryRequests);
    publishNumber(service, "ath10k-wmi-reg-caps-present", wmiRegCapsPresent ? 1 : 0);
    publishHex32(service, "ath10k-wmi-eeprom-rd", wmiRegCaps[0]);
    publishHex32(service, "ath10k-wmi-reg-cap1", wmiRegCaps[2]);
    publishHex32(service, "ath10k-wmi-low2", wmiRegCaps[5]);
    publishHex32(service, "ath10k-wmi-high2", wmiRegCaps[6]);

    // M1-b2 WMI INIT / vdev
    publishString(service, "ath10k-wmi-event-status", wmiEventStatus ? wmiEventStatus : "unknown");
    publishNumber(service, "ath10k-wmi-credits-total", wmiCredits.total);
    publishNumber(service, "ath10k-wmi-credits-available", wmiCredits.available);
    publishNumber(service, "ath10k-wmi-credits-outstanding", wmiCredits.outstanding);
    publishNumber(service, "ath10k-wmi-credit-size", wmiCredits.size);
    publishNumber(service, "ath10k-wmi-init-ok", wmiInitOk ? 1 : 0);
    publishString(service, "ath10k-wmi-init-status", wmiInitStatus ? wmiInitStatus : "unknown");
    publishNumber(service, "ath10k-wmi-init-tx-bytes", wmiInitTxBytes);
    publishNumber(service, "ath10k-wmi-init-wait-ms", wmiInitWaitMs);
    publishNumber(service, "ath10k-wmi-host-memory-chunks", wmiHostMemoryCount);
    publishNumber(service, "ath10k-wmi-host-memory-bytes", wmiHostMemoryBytes);
    publishNumber(service, "ath10k-wmi-ready-event", wmiReadyEventReceived ? 1 : 0);
    publishNumber(service, "ath10k-wmi-ready-status", wmiReadyStatus);
    publishNumber(service, "ath10k-vdev-ok", wmiVdevOk ? 1 : 0);
    publishString(service, "ath10k-vdev-status", wmiVdevStatus ? wmiVdevStatus : "unknown");
    publishNumber(service, "ath10k-vdev-tx-consumed", wmiVdevTxConsumed ? 1 : 0);
    publishNumber(service, "ath10k-vdev-tx-bytes", wmiVdevTxBytes);
    publishNumber(service, "ath10k-vdev-wait-ms", wmiVdevWaitMs);
    publishNumber(service, "ath10k-wmi-seq", wmiSeq);
    publishNumber(service, "ath10k-target-mac-valid", targetMacValid ? 1 : 0);
    {
        char macText[24];
        snprintf(macText, sizeof(macText), "%02x:%02x:%02x:%02x:%02x:%02x",
                 targetMac[0], targetMac[1], targetMac[2],
                 targetMac[3], targetMac[4], targetMac[5]);
        publishString(service, "ath10k-target-mac", macText);
    }
    // M1-c2 HTT RX
    publishNumber(service, "ath10k-wmi-echo-ok", echoBarrierOk ? 1 : 0);
    publishNumber(service, "ath10k-wmi-echo-seq", wmiEchoSeq);
    publishString(service, "ath10k-wmi-echo-status",
                  wmiEchoStatus ? wmiEchoStatus : "not-run");
    // M1d79：echo 回复取证。replies>0 说明固件确实回了 0x1d001；
    // early>0 说明回复是在提交/回收窗口内被解析的（原来会被丢掉）。
    publishNumber(service, "ath10k-wmi-echo-replies", wmiEchoReplies);
    publishNumber(service, "ath10k-wmi-echo-reply-early", wmiEchoReplyEarly);
    publishNumber(service, "ath10k-wmi-echo-reply-late", wmiEchoReplyLate);
    publishNumber(service, "ath10k-htt-setup-ok", httSetupOk ? 1 : 0);
    publishString(service, "ath10k-htt-setup-status",
                  httSetupStatus ? httSetupStatus : "unknown");
    publishNumber(service, "ath10k-htt-setup-stage", httSetupStage);
    publishNumber(service, "ath10k-htt-version-received", httVersionReceived ? 1 : 0);
    publishNumber(service, "ath10k-htt-version-major", httVersionMajor);
    publishNumber(service, "ath10k-htt-version-minor", httVersionMinor);
    publishNumber(service, "ath10k-htt-messages", httMessages);
    publishNumber(service, "ath10k-htt-last-type", httLastType);
    publishNumber(service, "ath10k-htt-rx-posted", httRxRingPosted);
    publishNumber(service, "ath10k-htt-rx-pool-bytes",
                  static_cast<UInt64>(Ath10k::kHTTRxPosted) * Ath10k::kHTTRxBufferBytes);

    // M1-c1 / M1-c3 扫描结果（搬进独立函数：每轮扫描结束要单独刷新）
    publishScanResultsProperties();

    {
        char hex[sizeof(httLastPrefix) * 3 + 1];
        static const char digits[] = "0123456789abcdef";
        UInt32 pos = 0;
        for (UInt32 i = 0; i < httLastPrefixBytes && pos + 3 < sizeof(hex); ++i) {
            hex[pos++] = digits[httLastPrefix[i] >> 4];
            hex[pos++] = digits[httLastPrefix[i] & 15];
            hex[pos++] = ' ';
        }
        hex[pos] = 0;
        publishString(service, "ath10k-htt-last-prefix", pos ? hex : "(empty)");
        publishNumber(service, "ath10k-htt-last-prefix-bytes", httLastPrefixBytes);
    }

    publishString(service, "ath10k-wmi-tx-fail", wmiTxFail ? wmiTxFail : "none");
    publishNumber(service, "ath10k-wmi-tx-poisoned", wmiTxPoisoned ? 1 : 0);
    publishNumber(service, "ath10k-wmi-rx-poisoned", wmiRxPoisoned ? 1 : 0);
    publishNumber(service, "ath10k-wmi-tx-src-write", wmiTxSrcWrite);
    publishNumber(service, "ath10k-wmi-tx-src-read", wmiTxSrcRead);
    publishHex32(service, "ath10k-fw-indicator", fwIndicator);
    publishHex32(service, "ath10k-fw-indicator-baseline", fwIndicatorBaseline);
    publishNumber(service, "ath10k-firmware-crash", firmwareCrash ? 1 : 0);
    publishNumber(service, "ath10k-ce1-runtime-armed", runtimeRxArmed ? 1 : 0);
    publishNumber(service, "ath10k-ce1-runtime-poisoned", runtimeRxPoisoned ? 1 : 0);
    publishNumber(service, "ath10k-htc-control-tx-poisoned", htcControlTxPoisoned ? 1 : 0);


    // WMI 事件原始前缀（最多 48 字节的十六进制串）——解析失败时唯一的调试依据
    {
        char hex[sizeof(wmiEvtPrefix) * 3 + 1];
        static const char digits[] = "0123456789abcdef";
        UInt32 pos = 0;
        for (UInt32 i = 0; i < wmiEvtPrefixBytes && pos + 3 < sizeof(hex); ++i) {
            hex[pos++] = digits[wmiEvtPrefix[i] >> 4];
            hex[pos++] = digits[wmiEvtPrefix[i] & 15];
            hex[pos++] = ' ';
        }
        hex[pos] = 0;
        publishString(service, "ath10k-wmi-evt-prefix", pos ? hex : "(empty)");
        publishNumber(service, "ath10k-wmi-evt-prefix-bytes", wmiEvtPrefixBytes);
    }

    if (hwCandidate) {
        publishString(service, "ath10k-chip-name", hwCandidate->chipName);
        publishString(service, "ath10k-target-revision", hwCandidate->targetRevision);
        publishString(service, "ath10k-firmware-dir", hwCandidate->firmwareDirectory);
    } else {
        publishString(service, "ath10k-chip-name", "unmatched");
    }
}

// ---------------------------------------------------------------------------
// 信道表（M0 静态标准信道；M1 后由固件/board data 精化）
// ---------------------------------------------------------------------------
void Ath10kHal::
initChannelMap()
{
    struct ieee80211_channel *c;

    for (u_int ch = 1; ch <= 14; ch++) {
        c = &ic.ic_channels[ch];
        c->ic_freq  = ieee80211_ieee2mhz(ch, IEEE80211_CHAN_2GHZ);
        c->ic_flags = IEEE80211_CHAN_CCK | IEEE80211_CHAN_OFDM |
                      IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ |
                      IEEE80211_CHAN_HT20;
    }

    static const u_int ch5g[] = {
        36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112,
        116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165
    };
    for (u_int i = 0; i < (u_int)(sizeof(ch5g) / sizeof(ch5g[0])); i++) {
        const u_int ch = ch5g[i];
        c = &ic.ic_channels[ch];
        c->ic_freq  = ieee80211_ieee2mhz(ch, IEEE80211_CHAN_5GHZ);
        c->ic_flags = IEEE80211_CHAN_A | IEEE80211_CHAN_5GHZ |
                      IEEE80211_CHAN_HT20 | IEEE80211_CHAN_VHT80;
        if ((ch >= 52 && ch <= 64) || (ch >= 100 && ch <= 144))
            c->ic_flags |= IEEE80211_CHAN_DFS | IEEE80211_CHAN_PASSIVE;
    }
}

// ---------------------------------------------------------------------------
// net80211 回调（M1-c3 起接管 SCAN；其余状态仍交回协议栈）
// ---------------------------------------------------------------------------
int Ath10kHal::
ath_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
    struct _ifnet *ifp = &ic->ic_ac.ac_if;
    auto *self = static_cast<Ath10kHal *>(ifp->if_softc);
    if (!self) {
        ++gNewstateSoftcMiss;
        IOLog("Ath10kHal: newstate=%d without softc（忽略） if_softc=%p\n",
              (int)nstate, ifp->if_softc);
        return 0;
    }
    ++self->newstateCalls;
    self->newstateLastState = (UInt32)nstate;
    if (nstate == IEEE80211_S_SCAN)
        ++self->newstateScanCalls;
    return self->handleNewState(ic, nstate, arg);
}

int Ath10kHal::
handleNewState(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
    if (nstate == IEEE80211_S_SCAN) {
        // A partial PADDR A-MSDU belongs to the previous association attempt.
        // Do not mutate the RX-owned accumulator from this callback context;
        // request a reset that the serialized WMI pump consumes before its
        // next queued PADDR retry/dispatch.
        if (!shuttingDown && wmiPumpStateLock) {
            IOSimpleLockLock(wmiPumpStateLock);
            rxAmsduResetPending = true;
            IOSimpleLockUnlock(wmiPumpStateLock);
        }

        // 上一次连接尝试被 net80211 回退到 SCAN（关联超时/被拒）：
        // 必须复位本次尝试的状态，否则 joinTriggered 会永久为 true，
        // 开机后只能试一次（真机 M1d33 连点多次全是 "kick-ignored-already"）。
        // 同时加冷却，避免 SCAN→AUTH→abort→SCAN 的自激循环（r0 卡死模式）。
        // M1d45：复位条件原来要求 joinStage > 0。但"触发成功、runJoinPrepare
        // 却没成功"时 joinStage 仍是 0，于是 joinTriggered 永久为 true，
        // 之后所有点击都被丢弃、连扫描都不再排队（真机就是这样"点了没反应"）。
        if (joinTriggered || joinTriggerPending || joinStage > 0) {
            ++joinAbortResets;
            joinTriggered = false;
            joinTriggerPending = false;
            joinStage = 0;
            // joinCommands / joinCommandFails 是累计诊断，复位时**不清零**，
            // 否则失败历史会在下次尝试时被抹掉（M1d34 真机就丢了现场）。
            joinNextAllowedTick = scanTickCount + kJoinRetryCooldownTicks;
            joinStatus = "join-aborted-reset";
            IOLog("Ath10kHal: 连接回退到 SCAN，复位尝试状态（第 %u 次）\n",
                  joinAbortResets);

        }

        // 清理调度只看固件状态，不能被 joinTriggered/joinStage 的
        // stale 复位挡住（P0-4）。
        if (vdevStartIssued || vdevStarted || vdevStopIssued ||
            peerCreateIssued || peerCreated || peerCacheUsed || peerMapped) {
            markConnectionCleanupPending();
            scheduleJoinWork();
        }

        // 全信道扫描由固件一次完成，这里只切状态并把重活排到 thread_call。
        // 调用方（WCL / net80211 的 next_scan）通常持有 workloop，不能阻塞。
        const enum ieee80211_state ostate = ic->ic_state;
        ic->ic_state = nstate;
        ieee80211_set_link_state(ic, LINK_STATE_DOWN);
        IOLog("Ath10kHal: newstate %d -> SCAN\n", (int)ostate);
        if (scanDisabled) {
            scanFeedStatus = scanSelfFused ? "disabled-self-fused" : "disabled-by-boot-arg";
            return 0;
        }

        // M1-d：**连接意图优先**。
        // WCL 接受连接请求后会把状态强制回 SCAN 来"通知"驱动；这里必须最先处理，
        // 不能等到 1 Hz 节拍（macOS 等不到就会 abort，真机 wcl-join-aborts=2）。
        if (joinEnabled && !joinTriggerPending && !joinTriggered &&
            (ic->ic_wcl_join_requested || ic->ic_des_esslen != 0)) {
            joinNextAllowedTick = scanTickCount + 10;
            if (hasJoinTarget()) {
                ++joinTriggerCount;
                joinTriggerPending = true;
                joinStatus = "join-trigger-immediate";
                IOLog("Ath10kHal: JOIN 接受连接后立即排队 end_scan\n");
                queueScanWork();
                return 0;
            }
            ++joinTargetMisses;
            IOLog("Ath10kHal: JOIN 目标 AP 不在 ic_tree（等下一轮扫描）\n");
        }

        // 开机静默期内不排队：状态已经切到 SCAN，静默期结束后由 1 Hz 定时器
        // 按"系统是否在请求扫描"决定是否开新一轮（见 scanTick）。
        if (scanTickCount < kScanGraceTicks) {
            scanFeedStatus = "waiting-grace-window";
            return 0;
        }
        if (!queueScanWork())
            return EIO;
        return 0;
    }

    // ---- M1-d：连接流程 ----
    // M1d47：这里**不再同步执行**任何固件命令。
    // itlwm 的 iwx/iwm 都是"记录目标状态 → 排到专用 worker → 立即返回"，
    // 由 worker 完成固件动作后再调 sc_newstate（见 iwx_newstate_task /
    // iwm_newstate_task）。原来的写法会在 RX 泵线程喂关联响应的过程中阻塞
    // 十几秒，期间收不到任何帧，四步握手永远等不到。
    if (nstate == IEEE80211_S_AUTH) {
        joinStateSinceTick = scanTickCount;
        if (joinEnabled)
            startRxPump();          // auth/assoc 响应要靠它收（幂等）
    }
    if (nstate == IEEE80211_S_ASSOC || nstate == IEEE80211_S_RUN)
        joinStateSinceTick = scanTickCount;
    if (nstate == IEEE80211_S_INIT) {
        // INIT 不需要固件动作，直接交回 net80211
        if (defaultNewState)
            return defaultNewState(ic, nstate, arg);
        return 0;
    }
    enqueueNewState(nstate, arg);
    return 0;
}

// ---------------------------------------------------------------------------
// M1d47：状态机 worker（对齐 itlwm 的 newstate_task）
//   - 生产者：net80211 的 ic_newstate 回调（可能来自 RX 泵线程 / 扫描 worker）
//   - 消费者：唯一一个 thread_call，串行执行；每个状态完成后才调 defaultNewState
//   - 队列只用 IOSimpleLock 保护几行入队/出队，临界区极短
// ---------------------------------------------------------------------------
void Ath10kHal::
enqueueNewState(enum ieee80211_state nstate, int arg)
{
    if (shuttingDown)
        return;
    if (!stateQueueLock) {
        // 多个上下文可能同时请求状态转换；没有队列锁时绝不退化为同步
        // 执行，否则 RX pump 与扫描 worker 会并发操作同一 WMI/连接状态。
        ++joinStateDrops;
        joinStatus = "state-queue-lock-unavailable";
        IOLog("Ath10kHal: newstate=%d dropped (state queue lock unavailable)\n",
              (int)nstate);
        return;
    }

    IOSimpleLockLock(stateQueueLock);
    pendingStates.push(static_cast<int>(nstate), arg);   // 满则丢最旧（策略层已测）
    IOSimpleLockUnlock(stateQueueLock);

    scheduleJoinWork();
}

void Ath10kHal::
joinWorkEntry(thread_call_param_t p0, thread_call_param_t)
{
    auto *self = static_cast<Ath10kHal *>(p0);
    if (self)
        self->runJoinWork();
}

void Ath10kHal::
runJoinWork()
{
    if (!stateQueueLock)
        return;
    IOSimpleLockLock(stateQueueLock);
    if (shuttingDown) {
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    if (joinWorkRunning) {
        joinWorkRerunPending = true;
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    joinWorkRunning = true;
    joinWorkRerunPending = false;
    ++joinWorkRuns;
    IOSimpleLockUnlock(stateQueueLock);

    // Producers set joinWorkRerunPending instead of entering this ONCE call
    // again while it is active. Drain all work already present, then perform
    // the final pending check and clear joinWorkRunning atomically.
    for (;;) {
        for (;;) {
            if (takeConnectionCleanupPending()) {
                bool cleanupOk = false;
                if (!joinLockAcquire("cleanup")) {
                    markConnectionCleanupPending();
                } else {
                    cleanupOk = cleanupPreviousConnection();
                    if (!cleanupOk)
                        IOLog("Ath10kHal: 异步清理上一轮 PEER/VDEV 未完全成功，暂停状态队列\n");
                    joinLockRelease();
                    if (!cleanupOk)
                        markConnectionCleanupPending();
                }
                // Do not advance AUTH/RUN while the previous peer/VDEV still
                // owns firmware state or DMA. The TX completion, WMI credit,
                // or late PEER_UNMAP path will schedule this worker again.
                if (!cleanupOk)
                    break;
            }
            Ath10k::NewStateItem item;
            bool have = false;
            IOSimpleLockLock(stateQueueLock);
            have = pendingStates.pop(item);
            IOSimpleLockUnlock(stateQueueLock);
            if (!have || shuttingDown)
                break;

            // 固件动作（有界、串行、失败只记录）
            bool firmwareReady = true;
            if (item.nstate == IEEE80211_S_AUTH) {
                if (joinEnabled && !runJoinPrepare()) {
                    firmwareReady = false;
                    IOLog("Ath10kHal: JOIN prepare FAILED status=%s（不推进到 AUTH）\n",
                          joinStatus ? joinStatus : "?");
                }
            } else if (item.nstate == IEEE80211_S_RUN) {
                if (joinEnabled && !runJoinComplete()) {
                    firmwareReady = false;
                    IOLog("Ath10kHal: JOIN complete FAILED status=%s\n",
                          joinStatus ? joinStatus : "?");
                }
            }

            // M1d54：固件侧没准备好就**不要**推进 net80211 状态机。
            // 之前即使 prepare 失败也照样 defaultNewState(AUTH)，net80211 于是发出
            // 认证帧（真机 M1d53：auth-frame-count=1 但 peer-mapped=0），AP 不可能响应。
            if (!firmwareReady) {
                IOLog("Ath10kHal: 连接准备失败，退回 SCAN（state=%d）\n", (int)ic.ic_state);
                // 不能调用 net80211 默认回调（它不会回调 ath_newstate，
                // P0-1）。走自己的 SCAN 分支，复位 join 状态并排清理。
                handleNewState(&ic, IEEE80211_S_SCAN, item.arg);
                continue;
            }

            // 固件就绪后才推进 net80211 状态机（与 iwx/iwm 一致）
            const enum ieee80211_state ns = static_cast<enum ieee80211_state>(item.nstate);
            IOLog("Ath10kHal: newstate -> %d（worker 转交 net80211）\n", (int)ns);
            const int nsResult = defaultNewState ? defaultNewState(&ic, ns, item.arg) : 0;
            if (ns == IEEE80211_S_RUN && nsResult == 0)
                ++joinEnteredRun;

            // M1d52：泵必须在状态真正变成 AUTH/RUN **之后**启动。
            // 之前放在 defaultNewState 之前，runRxPump 的循环条件是
            // `ic_state >= IEEE80211_S_AUTH`，当时还是 SCAN → 线程立刻退出，
            // 认证响应没人收（真机表现为 mgmt-tx-completed=1 但 mgmt-rx-auth=0）。
            if (ns >= IEEE80211_S_AUTH)
                startRxPump();
        }

        IOSimpleLockLock(stateQueueLock);
        const bool rerun = joinWorkRerunPending && !shuttingDown;
        joinWorkRerunPending = false;
        if (!rerun)
            joinWorkRunning = false;
        IOSimpleLockUnlock(stateQueueLock);
        if (!rerun)
            return;
    }
}

int Ath10kHal::
ath_set_key(struct ieee80211com *ic, struct ieee80211_node *ni,
            struct ieee80211_key *k)
{
    if (!ic || !k)
        return EINVAL;
    auto *self = static_cast<Ath10kHal *>(ic->ic_ac.ac_if.if_softc);
    if (!self)
        return EINVAL;
    return self->installKey(ni, k) ? 0 : EINVAL;
}

bool Ath10kHal::
installKeyLocked(struct ieee80211_node *ni, struct ieee80211_key *k)
{
    ++keyCalls;
    if (!joinEnabled || shuttingDown || !attached || !k) {
        ++keyFails;
        return false;
    }
    if (!ni) {
        ++keyFails;
        joinStatus = "key-no-node";
        return false;
    }
    if (!wmiTxBuffer.allocated()) {
        ++keyFails;
        joinStatus = "key-no-buffer";
        return false;
    }
    if (!ensureTargetAwake("set-key")) {
        ++keyFails;
        joinStatus = "key-target-asleep";
        return false;
    }

    Ath10k::WmiKeyParams p{};
    for (UInt32 i = 0; i < 6; ++i)
        p.peer[i] = ni->ni_bssid[i];

    const bool group = (k->k_flags & IEEE80211_KEY_GROUP) != 0;
    p.group = group;
    p.keyIndex = k->k_id;

    if (k->k_cipher == IEEE80211_CIPHER_CCMP)
        p.cipher = Ath10k::kWmiCipherCcmp;
    else if (k->k_cipher == IEEE80211_CIPHER_TKIP)
        p.cipher = Ath10k::kWmiCipherTkip;
    else {
        ++keyFails;
        joinStatus = "key-unsupported-cipher";
        IOLog("Ath10kHal: SET_KEY 不支持的 cipher=%d\n", (int)k->k_cipher);
        return false;
    }

    // 成对密钥固定 16 字节 CCMP；组密钥 CCMP 16 / TKIP 32（16 数据 + 8+8 MIC）
    UInt32 len = group ? (p.cipher == Ath10k::kWmiCipherTkip ? 32u : 16u) : 16u;
    if (len > sizeof(k->k_key))
        len = sizeof(k->k_key);
    p.keyLength = len;
    for (UInt32 i = 0; i < len; ++i)
        p.key[i] = k->k_key[i];

    // 802.11 的 TKIP 组密钥里 Michael MIC 顺序与固件期望相反，必须交换
    if (group && p.cipher == Ath10k::kWmiCipherTkip && len >= 32) {
        for (UInt32 i = 0; i < 8; ++i) {
            const UInt8 t = p.key[16 + i];
            p.key[16 + i] = p.key[24 + i];
            p.key[24 + i] = t;
        }
    }
    if (group) {
        const UInt64 rsc = k->k_rsc[0];
        for (UInt32 i = 0; i < 6; ++i)
            p.rsc[i] = static_cast<UInt8>((rsc >> (8 * i)) & 0xff);
    }

    UInt8 *buf = static_cast<UInt8 *>(wmiTxBuffer.virtualAddress());
    const UInt32 bytes = Ath10k::wmiSetKeyBytes(p);
    if (!Ath10k::buildWMISetKey(buf, Ath10k::kWMICommandBufferBytes,
                                wmiEndpoint, static_cast<UInt8>(wmiSeq), p)) {
        ++keyFails;
        joinStatus = "key-build";
        return false;
    }
    bool keySubmitted = false;
    for (UInt32 attempt = 0; attempt < 4; ++attempt) {
        if (wmiSubmitAndReclaim(bytes, 2000)) {
            keySubmitted = true;
            break;
        }
        // no-credit 时 reserve 失败，命令没有入环，不存在重复提交风险。
        if (!wmiTxFail || strcmp(wmiTxFail, "no-credit") != 0)
            break;
        ++keyCreditRetries;
        IOLog("Ath10kHal: SET_KEY no-credit retry #%u\n", keyCreditRetries);
        for (UInt32 i = 0; i < 10; ++i) {
            bool gotEvent = false;
            if (!wmiPumpOnce(gotEvent))
                break;
            IOSleep(2);
        }
    }
    if (!keySubmitted) {
        ++keyFails;
        joinStatus = wmiTxFail ? wmiTxFail : "key-submit";
        IOLog("Ath10kHal: SET_KEY 提交失败 reason=%s\n", joinStatus);
        return false;
    }

    ++keyInstalled;
    keyLastCipher = p.cipher;
    keyLastGroup = group ? 1u : 0u;
    keyLastLen = len;
    keyLastIndex = p.keyIndex;
    joinStateSinceTick = scanTickCount;
    if (group) {
        ++keyGroupInstalled;
        joinStatus = "key-group-installed";
    } else {
        ++keyPairInstalled;
        joinStatus = "key-pair-installed";
        // M1d139（2026-11-29 真机）：镜像 net80211 msg3 处理（ieee80211_pae_input.c:599）
        // 的行为——PTK 安装成功后置 RXPROT。实测当 msg3 的 PTK 分支因
        // RSN_NEW_PTK 缺失被 net80211 跳过时（本机 WCL join 路径的 supplicant
        // 时序问题），RXPROT 永远不会置位，此后所有已解密数据帧即使带
        // HWDEC 标志也会全部进 input.c:609 的 is_rx_nowep 丢弃分支
        // （真机证据：rx-bsd-input=0、is_rx_decap=0、ni-flags=0x26482 无 0x8）。
        // 我们负责固件解密，等价于"保护已就绪"，这里直接补上标志。
        if (ni && !(ni->ni_flags & IEEE80211_NODE_RXPROT)) {
            ni->ni_flags |= IEEE80211_NODE_RXPROT;
            IOLog("Ath10kHal: PTK 安装成功，补置 NODE_RXPROT（net80211 msg3 路径未完成）\n");
        }
    }
    IOLog("Ath10kHal: SET_KEY ok group=%d idx=%u cipher=%u len=%u authorized=%d\n",
          (int)group, p.keyIndex, p.cipher, p.keyLength, (int)portAuthorized);

    // 安全网络：PTK 已经进固件，现在才把 peer 置为"已授权"（参考实现 securityPhase 3）。
    // 放到这里而不是 RUN，是为了不让固件在无密钥时过滤明文 EAPOL。
    if (!group && !portAuthorized) {
        if (submitPeerAuthorize(true))
            IOLog("Ath10kHal: 密钥就绪，PEER_AUTHORIZE=1 已下发\n");
        else
            IOLog("Ath10kHal: 密钥就绪后 PEER_AUTHORIZE=1 失败 reason=%s（不阻断）\n",
                  joinLastFailReason ? joinLastFailReason : "?");
    }
    publishScanResultsProperties();
    return true;
}

void Ath10kHal::
ath_delete_key(struct ieee80211com *ic, struct ieee80211_node *ni,
               struct ieee80211_key *k)
{
}

void Ath10kHal::
ath_start(struct _ifnet *ifp)
{
    ifp->if_flags &= ~IFF_OACTIVE;
    // net80211 的 IEEE80211_SEND_MGMT 会把帧放进 ic_mgtq 再调这里
    auto *self = static_cast<Ath10kHal *>(ifp->if_softc);
    if (self) {
        self->serviceMgmtQueue();
        self->serviceDataQueue();
    }
}

// ---------------------------------------------------------------------------
// M1-d：管理帧发送（HTT TX / CE4）
//
// 认证/关联帧由 net80211 的 ieee80211_send_mgmt() 构造好放进 ic->ic_mgtq，
// 这里只负责搬运 + 发出去 + 等发送完成（HTT MGMT_TX_COMPLETION = 0x0e）。
// 同一时刻只允许一条在途帧：缓冲区是一条，且管理帧本来就少。
// ---------------------------------------------------------------------------
// M1d68：把"稍后再发"变成毫秒级，而不是等 1 Hz 看门狗。
// 参考实现的运行时是 10 ms 轮询（Ath10kPCIDevice serviceRuntime），
// 我们这里用 thread_call 复现同样的效果。
void Ath10kHal::
scheduleTxService(UInt32 delayMs)
{
    // M1d69：用**延迟**触发，而不是立即重入。
    // 立即重入会形成 serviceXxxQueue → 忙 → schedule → runTxService →
    // serviceXxxQueue 的自旋（真机 M1d68 记到 17646 次），把 CPU 打满还
    // 拖慢了真正的补泵。thread_call 自身会合并重复的 enter。
    // Serialize scheduling against detach/releaseAll. A producer must not
    // race thread_call_cancel_wait/free with a stale txCall pointer.
    if (!stateQueueLock)
        return;
    IOSimpleLockLock(stateQueueLock);
    if (!shuttingDown && txCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(txCall, deadline);
    }
    IOSimpleLockUnlock(stateQueueLock);
}

void Ath10kHal::
cancelTxService()
{
    thread_call_t call = nullptr;
    if (stateQueueLock) {
        IOSimpleLockLock(stateQueueLock);
        call = txCall;
        txCall = nullptr;
        IOSimpleLockUnlock(stateQueueLock);
    } else {
        call = txCall;
        txCall = nullptr;
    }
    if (call) {
        thread_call_cancel_wait(call);
        thread_call_free(call);
    }
}

void Ath10kHal::
serviceMgmtQueue()
{
    if (!joinEnabled || shuttingDown || !attached)
        return;
    // 三个并发入口共用 CE4 唯一在途槽；锁缺失时禁止发送，不允许无锁回退。
    if (!txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        return;
    }
    if (!IOLockTryLock(txQueueLock)) {
        ++txQueueLockSkips;
        scheduleTxService();
        return;
    }
    serviceMgmtQueueLocked();
    IOLockUnlock(txQueueLock);
}

void Ath10kHal::
serviceMgmtQueueLocked()
{
    if (!joinEnabled || shuttingDown || !attached)
        return;
    if (connectionCleanupActive || connectionCleanupBlocked)
        return;
    serviceTxWatchdog();
    // A failed completion owns the retry image until its retry is submitted
    // or the bounded retry budget is exhausted. Do not dequeue a newer frame
    // and overwrite mgmtRetryBuffer in the meantime.
    if (mgmtRetryPending) {
        scheduleTxService(50);
        return;
    }
    if (httTxOwned) {
        // M1d68：不再计"丢弃"——帧仍留在 ic_mgtq 里，只是这一轮没轮到。
        // 真正的问题是没人再来叫我们：原来只能等 1 Hz 的看门狗，
        // 期间 EAPOL 回复会被一直压着（真机 M1d67 mgmt-tx-dropped=568 却只发出 2 帧）。
        ++mgmtTxDeferred;
        joinStatus = "mgmt-tx-busy";
        scheduleTxService();
        return;
    }
    if (!txFrameBuffer.allocated() || !txFragBuffer.allocated() ||
        !txPacketBuffer.allocated())
        return;

    mbuf_t m = mq_dequeue(&ic.ic_mgtq);
    if (!m)
        return;
    // ieee80211_send_mgmt() 会把节点放进 mbuf 的 rcvif 并 ref 一次；
    // 驱动发完必须 release（itlwm 的 _iwm_start_task 就是这么做）。
    // 原实现直接 mbuf_freem，节点引用会一直泄漏。
    struct ieee80211_node *ni =
        reinterpret_cast<struct ieee80211_node *>(mbuf_pkthdr_rcvif(m));
    const UInt32 length = static_cast<UInt32>(mbuf_len(m));
    if (length < 24 || length > kMgmtTxBufferBytes) {
        ++mgmtTxDropped;
        joinStatus = "mgmt-tx-length";
        mbuf_freem(m);
        if (ni)
            ieee80211_release_node(&ic, ni);
        return;
    }
    bcopy(mtod(m, void *), txFrameBuffer.virtualAddress(), length);
    mbuf_freem(m);

    // M1d63：关联请求补 Privacy 位（net80211 的 STA 模式不会设置它，
    // 而参考实现对安全网络显式置 0x10；缺这一位时 AP 静默丢弃关联请求）。
    if (Ath10k::ensureAssocPrivacy(static_cast<UInt8 *>(txFrameBuffer.virtualAddress()),
                                   length,
                                   (ic.ic_flags & (IEEE80211_F_RSNON | IEEE80211_F_WEPON)) != 0))
        ++assocPrivacyFixups;

    // M1d84（临时诊断）：把**认证请求**补齐到 50 字节以上。
    //
    // 动机：真机上 ≤50 字节的管理帧（认证 30 字节）AP 一定回应，
    // >50 字节的（关联 107 字节）AP 从不回应，两台不同 AP 表现一致。
    // 50 正好是 HTT TX 描述符的内联上限（buildHTTPacket 的 prefetch=50），
    // 超过部分必须由固件从 DMA 地址读取。若撑大后的认证帧也不再被回应，
    // 就证明">50 字节的管理帧实际没有正确上空中"，根因即 DMA 读取路径。
    //
    // 认证帧按 802.11 允许携带 IE；这里追加一个厂商私有 IE（221），
    // 内容为 00:50:f2 + 0x11 + 0x01 + 0x00 + 填充零，AP 应忽略它。
    // M1d86：M1d84 的"撑大认证帧"实验已完成（结论：>50 字节可以正常发出），
    // 这里撤掉。真机 M1d85 显示认证帧本身会因弱信号偶发 status=2，
    // 撑大只会增加变量。
    UInt32 txLength = length;

    // 保存关联请求原始帧，供“关联响应丢失”时定向重发（M1d95）。
    // M1d85 的 IE 变体实验只在 ath10k_assoc_variants=1 时启用。
    {
        auto *w = static_cast<UInt8 *>(txFrameBuffer.virtualAddress());
        if (txLength >= 28 && (w[0] & 0x0f) == 0x00 && (w[0] & 0xf0) == 0x00) {
            if (txLength <= sizeof(assocOriginalBuffer)) {
                bcopy(w, assocOriginalBuffer, txLength);
                assocOriginalLength = txLength;
            }
            assocLastTxTick = scanTickCount;
            ++assocTxCount;
            if (joinAssocVariants) {
                const UInt32 variant = assocTxCount % 3;
                txLength = ath10kApplyAssocVariant(w, txLength, variant);
                assocVariantSent = variant;
            }
        }
    }

    const bool ok = submitMgmtFrame(
        static_cast<const UInt8 *>(txFrameBuffer.virtualAddress()), txLength);
    if (ni)
        ieee80211_release_node(&ic, ni);
    (void)ok;
}

// 单次尝试：认证/关联帧走 HTT TX（CE4），等 0xe 完成事件。
bool Ath10kHal::
submitMgmtFrameOnce(const UInt8 *frame, UInt32 length, bool internal)
{
    if (!joinEnabled || !httEndpoint || httEndpoint == 0xff)
        return false;
    // Every caller holds txQueueLock. Recheck ownership at the final submit
    // boundary so a stale worker-side precheck cannot replace an active frame.
    if (connectionCleanupActive || connectionCleanupBlocked) {
        ++mgmtTxDeferred;
        joinStatus = "connection-cleanup-active";
        return false;
    }
    const bool retryBufferIsSource = frame == mgmtRetryBuffer;
    if (mgmtRetryPending && !retryBufferIsSource) {
        ++mgmtTxDeferred;
        joinStatus = "mgmt-retry-pending";
        return false;
    }
    if (httTxOwned) {
        ++mgmtTxDeferred;
        joinStatus = "mgmt-tx-busy";
        return false;
    }
    if (!frame || length < 24 || length > kMgmtTxBufferBytes ||
        !txFrameBuffer.allocated() || length > txFrameBuffer.length()) {
        ++mgmtTxFailed;
        joinStatus = "mgmt-tx-buffer";
        return false;
    }
    if (!ensureTargetAwake("mgmt-tx")) {
        ++mgmtTxFailed;
        joinStatus = "mgmt-tx-target-asleep";
        return false;
    }

    mgmtRetryPending = false;
    // An asynchronous retry submits directly from mgmtRetryBuffer. Preserve
    // that source copy until CE4 accepts the retry; a failed attempt must not
    // erase the only frame image that can be retried later.
    if (!internal || !retryBufferIsSource)
        mgmtRetryLength = 0;
    if (!internal)
        mgmtRetryCount = 0;

    // M1d52：认证帧取证（参考实现里这一步靠日志，我们发到 ioreg）
    if (length >= 24 && (frame[0] & 0x0f) == 0x00 && (frame[0] & 0xf0) == 0xb0) {
        authFrameLen = length;
        bzero(authFramePrefix, sizeof(authFramePrefix));
        const UInt32 n = length < sizeof(authFramePrefix) ? length : sizeof(authFramePrefix);
        bcopy(frame, authFramePrefix, n);
        ++authFrameCount;
    }

    // 诊断：记录关联请求的 IE 标签序列。
    // 认证帧没有 IE，AP 总能回应；关联帧带 supported-rates/RSN/HT 等 IE，
    // 只要其中任何一个非法（最典型：rates 为空），AP 会直接丢弃不回。
    if (length >= 28 && (frame[0] & 0x0f) == 0 && ((frame[0] & 0xf0) == 0x00 ||
                                                   (frame[0] & 0xf0) == 0x20)) {
        const UInt32 ieOff = (frame[0] & 0xf0) == 0x20 ? 28 : 28;  // assoc/reassoc 固定字段 4 字节
        mgmtLastIeLen = length > ieOff ? length - ieOff : 0;
        UInt32 n = 0, p = ieOff;
        char tags[64];
        while (p + 2 <= length && n < sizeof(tags) - 4) {
            const UInt8 tag = frame[p];
            const UInt8 len = frame[p + 1];
            tags[n++] = "0123456789abcdef"[(tag >> 4) & 0xf];
            tags[n++] = "0123456789abcdef"[tag & 0xf];
            tags[n++] = '(';
            tags[n++] = (char)('0' + (len / 10) % 10);
            tags[n++] = (char)('0' + len % 10);
            tags[n++] = ')';
            tags[n++] = ' ';
            if (len == 0 && tag == 0) break;
            p += 2 + len;
        }
        tags[n ? n - 1 : 0] = '\0';
        bzero(mgmtLastIeTags, sizeof(mgmtLastIeTags));
        for (UInt32 i = 0; i < n && i + 1 < sizeof(mgmtLastIeTags); ++i)
            mgmtLastIeTags[i] = tags[i];
        ++mgmtAssocSeen;
        ++assocFrames;
        // 关联请求：24 头 + capability(2) + listen interval(2) = 28
        assocRsnLen = ath10kCopyIe(frame, length, 48, assocRsn,
                                   sizeof(assocRsn), 28);
        assocHtCapsLen = ath10kCopyIe(frame, length, 45, assocHtCaps,
                                      sizeof(assocHtCaps), 28);
        assocHeadLen = length < sizeof(assocHead) ? length : sizeof(assocHead);
        bcopy(frame, assocHead, assocHeadLen);
    }

    // HTT fragment DMA points at txFrameBuffer, not at the caller's source.
    // Async retries originate in mgmtRetryBuffer, so stage every source into
    // the actual DMA allocation before synchronizing and publishing it.
    UInt8 *dmaFrame = static_cast<UInt8 *>(txFrameBuffer.virtualAddress());
    if (!dmaFrame) {
        ++mgmtTxFailed;
        joinStatus = "mgmt-tx-buffer";
        return false;
    }
    if (frame != dmaFrame)
        bcopy(frame, dmaFrame, length);
    frame = dmaFrame;

    // fragment 数组：[u32 addr][u32 len]
    UInt8 *frag = static_cast<UInt8 *>(txFragBuffer.virtualAddress());
    bzero(frag, kMgmtTxFragmentBytes);
    Ath10k::htcWriteLE32(frag, static_cast<UInt32>(txFrameBuffer.dmaAddress()));
    Ath10k::htcWriteLE32(frag + 4, length);
    if (!txFrameBuffer.syncForDevice() || !txFragBuffer.syncForDevice()) {
        ++mgmtTxFailed;
        joinStatus = "mgmt-tx-sync";
        return false;
    }

    httTxIdCurrent = allocateTxIdLocked();
    if (httTxIdCurrent == 0xffffu) {
        ++mgmtTxFailed;
        return false;
    }
    httTxComplete = false;
    httTxStatus = 0;
    httTxOwned = true;
    txCe4StallLogged = false;
    httTxKind = 1;
    mgmtTxLastSubtype = length >= 2 ? static_cast<UInt32>(frame[0] & 0xf0) : 0xff;
    mgmtTxLastLen = length;
    httTxStartAbs = mach_absolute_time();

    UInt8 *cmd = static_cast<UInt8 *>(txPacketBuffer.virtualAddress());
    const UInt32 bytes = Ath10k::buildHTTPacket(
        cmd, kMgmtTxCommandBytes, frame, length,
        static_cast<UInt32>(txFrameBuffer.dmaAddress()),
        static_cast<UInt32>(txFragBuffer.dmaAddress()),
        httEndpoint, mgmtTxSeq++, httTxIdCurrent, true);
    if (!bytes) {
        httTxOwned = false;
        ++mgmtTxFailed;
        joinStatus = "mgmt-tx-build";
        return false;
    }
    mgmtTxLastDescBytes = bytes;

    const char *reason = nullptr;
    bool uncertain = false;
    if (!ce4Submit(txPacketBuffer, bytes, &reason, &uncertain)) {
        if (!uncertain)
            httTxOwned = false;
        ++mgmtTxFailed;
        joinStatus = reason ? reason : "mgmt-tx-submit";
        return false;
    }
    ++mgmtTxSubmitted;
    ic.ic_ac.ac_if.if_timer = 1;      // 让控制器 watchdog 每秒回调（iwm 同款）

    // M1d48：**不在发送路径上等完成**（itlwm 的 _iwm_start_task 只提交，
    // 完成由事件异步处理，卡住交给 watchdog）。原来的 3×300 ms 同步等待
    // 会把调用线程（常常是 RX 泵线程）占住，期间收不到任何帧。
    // 这里只保存一份帧副本，供"完成事件报错"时异步重发。
    if (length <= sizeof(mgmtRetryBuffer)) {
        bcopy(frame, mgmtRetryBuffer, length);
        mgmtRetryLength = length;
    } else {
        mgmtRetryLength = 0;
    }
    joinStatus = "mgmt-tx-submitted";
    return true;
}

// 带重试的提交：真机实测认证帧的**首发**经常被固件报失败
// （mgmt-tx-failed 涨、mgmt-rx-auth 不动、net80211 在 AUTH 超时回退），
// 重发一次就能成功。完成状态非 0 说明帧确实没出去，重发是安全的。
bool Ath10kHal::
submitMgmtFrame(const UInt8 *frame, UInt32 length)
{
    static constexpr UInt32 kAttempts = 3;
    for (UInt32 attempt = 1; attempt <= kAttempts; ++attempt) {
        if (submitMgmtFrameOnce(frame, length)) {
            if (attempt > 1) {
                ++mgmtTxRetrySuccess;
                joinStatus = "mgmt-tx-ok-retry";
                IOLog("Ath10kHal: 管理帧第 %u 次尝试成功\n", attempt);
            }
            return true;
        }
        if (shuttingDown || httTxOwned || attempt == kAttempts)
            break;
        ++mgmtTxRetries;
        IOLog("Ath10kHal: 管理帧发送失败(%s)，第 %u 次重试\n",
              joinStatus ? joinStatus : "?", attempt);
        IOSleep(2);
    }

    // The management mbuf was already removed from ic_mgtq by the caller.
    // If every attempt failed before an uncertain doorbell handoff, preserve
    // the frame in the same bounded asynchronous retry path used for failed
    // HTT completions. Never replay while httTxOwned is still true.
    if (!shuttingDown && !httTxOwned && !mgmtRetryPending &&
        frame && length && length <= sizeof(mgmtRetryBuffer)) {
        bcopy(frame, mgmtRetryBuffer, length);
        mgmtRetryLength = length;
        mgmtRetryCount = 0;
        mgmtRetryPending = true;
        mgmtRetryDueAbs = mach_absolute_time() + 250ULL * 1000000ULL;
        scheduleTxService(250);
        joinStatus = "mgmt-tx-pre-submit-retry";
    }
    return false;
}

// M1-d3：数据面发送。帧来自 ifp->if_snd（以太网帧，固件负责 802.3→802.11 转换）。
void Ath10kHal::
serviceDataQueue()
{
    if (!joinEnabled || shuttingDown || !attached)
        return;
    // 同 serviceMgmtQueue：锁缺失时禁止修改 TX 在途槽或提交 DMA。
    if (!txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        return;
    }
    if (!IOLockTryLock(txQueueLock)) {
        ++txQueueLockSkips;
        scheduleTxService();
        return;
    }
    serviceDataQueueLocked();
    IOLockUnlock(txQueueLock);
}

void Ath10kHal::
serviceDataQueueLocked()
{
    if (!joinEnabled || shuttingDown || !attached || connectionCleanupActive || connectionCleanupBlocked)
        return;
    serviceTxWatchdog();
    if (httTxOwned || dataTxPending >= kDataTxSlots) {
        // 管理帧或数据槽忙时把帧留在 if_snd，完成事件会补泵。
        ++dataTxDeferred;
        return;
    }
    if (dataTxPending > 0 && !ce4DescriptorConsumed()) {
        ++dataTxDeferred;
        return;
    }
    if (!txFrameBuffer.allocated() || !txFragBuffer.allocated() ||
        !txPacketBuffer.allocated())
        return;

    struct _ifnet *ifp = &ic.ic_ac.ac_if;

    auto sendMbuf = [this](mbuf_t m) {
        // 同板卡参考实现 Ath10kMac 的 submitNetworkPacket：数据面交给
        // 固件的是 **802.3 以太网帧**，由固件完成 802.3→802.11 转换
        // 和 CCMP；host 不调用 ieee80211_encap()，也不做主机 CCMP。
        // 0x46 = 明文/未授权，0x42 = 已授权（固件按 key 加密）。
        // 关键：if_snd 里可能是链式 mbuf，mbuf_len() 只给首段长度，
        // 必须用 pkthdr 总长 + mbuf_copydata 才能拿到完整以太网帧。
        const UInt32 length = static_cast<UInt32>(mbuf_pkthdr_len(m));
        if (length < 14 || length > kMgmtTxBufferBytes) {
            ++dataTxDropped;
            mbuf_freem(m);
            return;
        }
        if (mbuf_copydata(m, 0, length, txFrameBuffer.virtualAddress()) != 0) {
            ++dataTxDropped;
            mbuf_freem(m);
            return;
        }
        mbuf_freem(m);
        submitDataFrame(static_cast<const UInt8 *>(txFrameBuffer.virtualAddress()),
                        length);
    };

    auto stashMbuf = [this](mbuf_t m) {
        const UInt32 length = static_cast<UInt32>(mbuf_pkthdr_len(m));
        if (dataSkipCount >= kDataSkipMax) {
            ++dataSkipDrops;
            mbuf_freem(m);
            return;
        }
        if (length < 14 || length > sizeof(dataSkipData[0]) ||
            mbuf_copydata(m, 0, length, dataSkipData[dataSkipTail]) != 0) {
            ++dataTxDropped;
            mbuf_freem(m);
            return;
        }
        dataSkipLength[dataSkipTail] = length;
        dataSkipRetries[dataSkipTail] = 0;
        dataSkipTail = (dataSkipTail + 1) % kDataSkipMax;
        ++dataSkipCount;
        mbuf_freem(m);
    };

    // M1d124/M1d125：RSN 握手以及整个 joinSequenceActive 期间，只允许
    // EAPOL 占用唯一的 CE4 TX 槽。普通数据（mDNS/IPv6/ARP）先扣下：
    //   - 握手期间它们会让 msg2 等 400 ms watchdog，AP 重发 msg1；
    //   - 密钥装好后如果立刻发数据，会和 join worker 的第二次
    //     PEER_AUTHORIZE/VDEV_UP 抢 CE4（真机 join-hist: ce4-busy）。
    const bool secureHandshake =
        (ic.ic_flags & IEEE80211_F_RSNON) && keyPairInstalled == 0;
    const bool holdNormalData = secureHandshake || joinSequenceActive;
    if (holdNormalData) {
        // A previously deferred EAPOL frame is kept at the head of dataSkip.
        // Retry it before scanning if_snd; ordinary staged data remains held.
        if (dataSkipCount) {
            const UInt32 idx = dataSkipHead;
            const UInt32 length = dataSkipLength[idx];
            const UInt32 retryCount = dataSkipRetries[idx];
            const UInt8 *staged = dataSkipData[idx];
            if (length >= 14 && staged[12] == 0x88 && staged[13] == 0x8e) {
                bcopy(staged, txFrameBuffer.virtualAddress(), length);
                dataSkipHead = (dataSkipHead + 1) % kDataSkipMax;
                --dataSkipCount;
                ++eapolPrioritySends;
                submitDataFrame(static_cast<const UInt8 *>(txFrameBuffer.virtualAddress()),
                                length, retryCount);
                return;
            }
        }
        mbuf_t eapol = nullptr;
        mbuf_t scanned[kDataSkipMax];
        UInt32 scannedCount = 0;
        while (scannedCount < kDataSkipMax) {
            mbuf_t next = ifq_dequeue(&ifp->if_snd);
            if (!next)
                break;
            if (ath10kMbufIsEapol(next)) {
                eapol = next;
                break;
            }
            scanned[scannedCount++] = next;
        }
        for (UInt32 i = 0; i < scannedCount; ++i)
            stashMbuf(scanned[i]);
        if (eapol) {
            ++eapolPrioritySends;
            sendMbuf(eapol);
        } else if (scannedCount) {
            ++dataTxHeldForHandshake;
        }
        return;
    }

    // M1d122：先补发被 EAPOL 旁路的普通帧，保持它们原来的相对顺序。
    // dataSkip 存的是以太网帧；密钥装好后直接按 secured 标志重发，
    // 由固件完成 802.3→802.11 和 CCMP。
    if (dataSkipCount) {
        const UInt32 idx = dataSkipHead;
        const UInt32 length = dataSkipLength[idx];
        const UInt32 retryCount = dataSkipRetries[idx];
        bcopy(dataSkipData[idx], txFrameBuffer.virtualAddress(), length);
        dataSkipHead = (dataSkipHead + 1) % kDataSkipMax;
        --dataSkipCount;
        submitDataFrame(static_cast<const UInt8 *>(txFrameBuffer.virtualAddress()),
                        length, retryCount);
        return;
    }

    mbuf_t m = ifq_dequeue(&ifp->if_snd);
    if (!m)
        return;

    if (ath10kMbufIsEapol(m)) {
        sendMbuf(m);
        return;
    }

    // EAPOL 若排在普通帧后面，先旁路最多 7 个普通帧把它找出来。
    mbuf_t scanned[kDataSkipMax];
    UInt32 scannedCount = 0;
    scanned[scannedCount++] = m;
    mbuf_t eapol = nullptr;
    while (scannedCount < kDataSkipMax) {
        mbuf_t next = ifq_dequeue(&ifp->if_snd);
        if (!next)
            break;
        if (ath10kMbufIsEapol(next)) {
            eapol = next;
            break;
        }
        scanned[scannedCount++] = next;
    }

    if (eapol) {
        for (UInt32 i = 0; i < scannedCount; ++i)
            stashMbuf(scanned[i]);
        ++eapolPrioritySends;
        sendMbuf(eapol);
        return;
    }

    // 没找到 EAPOL：首帧照常发送，其余按原顺序放入旁路环。
    sendMbuf(scanned[0]);
    for (UInt32 i = 1; i < scannedCount; ++i)
        stashMbuf(scanned[i]);
}

UInt16 Ath10kHal::
allocateTxIdLocked()
{
    // HTT TX IDs are shared by management and data frames. A completion
    // carries only the ID, so never reuse an ID while any host slot owns it.
    for (UInt32 attempt = 0; attempt < Ath10k::kTxIdModulus; ++attempt) {
        const UInt16 candidate = Ath10k::nextTxId(httTxId);
        httTxId = candidate;
        bool inUse = httTxOwned && httTxIdCurrent == candidate;
        for (UInt32 i = 0; i < kDataTxSlots && !inUse; ++i)
            inUse = dataTxSlots[i].owned && dataTxSlots[i].id == candidate;
        if (!inUse)
            return candidate;
    }
    joinStatus = "htt-tx-id-space-exhausted";
    return 0xffffu; // outside the firmware's 0..1055 ID range
}

bool Ath10kHal::
submitDataFrame(const UInt8 *frame, UInt32 length, UInt32 retryCount)
{
    if (!joinEnabled || !httEndpoint || httEndpoint == 0xff || !frame ||
        length < 14 || length > kMgmtTxBufferBytes)
        return false;

    // serviceDataQueueLocked() has already dequeued this Ethernet frame (or
    // removed it from dataSkip). A deterministic pre-doorbell failure must
    // not silently lose it. Requeue a bounded copy for the next TX service.
    // Once ce4Submit() reports an uncertain doorbell outcome, however, the
    // firmware may own the command and the frame must NOT be replayed.
    auto deferFrame = [this, frame, length, retryCount]() {
        if (retryCount >= kDataTxMaxSubmitRetries) {
            ++dataTxDropped;
            joinStatus = "data-tx-retry-limit";
            return;
        }
        ++dataTxDeferred;
        if (length <= sizeof(dataSkipData[0]) && dataSkipCount < kDataSkipMax) {
            const bool eapol = length >= 14 && frame[12] == 0x88 && frame[13] == 0x8e;
            UInt32 idx = dataSkipTail;
            if (eapol) {
                // EAPOL must bypass ordinary frames held during the RSN
                // handshake. Put a failed EAPOL retry at the head.
                dataSkipHead = (dataSkipHead + kDataSkipMax - 1) % kDataSkipMax;
                idx = dataSkipHead;
            }
            bcopy(frame, dataSkipData[idx], length);
            dataSkipLength[idx] = length;
            dataSkipRetries[idx] = static_cast<UInt8>(retryCount + 1);
            if (!eapol)
                dataSkipTail = (idx + 1) % kDataSkipMax;
            ++dataSkipCount;
            scheduleTxService(50);
        } else {
            ++dataSkipDrops;
            ++dataTxDropped;
            joinStatus = "data-tx-defer-queue-full";
        }
    };
    if (connectionCleanupActive || connectionCleanupBlocked) {
        joinStatus = "connection-cleanup-active";
        deferFrame();
        return false;
    }
    if (!ensureTargetAwake("data-tx")) {
        ++dataTxFailed;
        joinStatus = "data-tx-target-asleep";
        deferFrame();
        return false;
    }

    UInt32 slotIndex = 0;
    while (slotIndex < kDataTxSlots && dataTxSlots[slotIndex].owned)
        ++slotIndex;
    if (slotIndex == kDataTxSlots) {
        ++dataTxSlotDrops;
        deferFrame();
        return false;
    }

    auto &buffers = dataTxBuffers[slotIndex];
    if ((!buffers.payload.allocated() &&
         !buffers.payload.allocate(kMgmtTxBufferBytes, 128, nullptr,
                                   Ath10kDMABuffer::Role::Payload)) ||
        (!buffers.fragments.allocated() &&
         !buffers.fragments.allocate(kMgmtTxFragmentBytes, 16, nullptr)) ||
        (!buffers.command.allocated() &&
         !buffers.command.allocate(kMgmtTxCommandBytes,
                                   Ath10k::kCEDescriptorRingAlign, nullptr))) {
        ++dataTxFailed;
        joinStatus = "data-tx-allocation";
        deferFrame();
        return false;
    }
    if (!Ath10k::dmaSpan32(buffers.payload.dmaAddress(), kMgmtTxBufferBytes) ||
        !Ath10k::dmaSpan32(buffers.fragments.dmaAddress(), kMgmtTxFragmentBytes) ||
        !Ath10k::dmaSpan32(buffers.command.dmaAddress(), kMgmtTxCommandBytes)) {
        ++dataTxFailed;
        joinStatus = "data-tx-dma-span";
        deferFrame();
        return false;
    }

    bcopy(frame, buffers.payload.virtualAddress(), length);
    UInt8 *frag = static_cast<UInt8 *>(buffers.fragments.virtualAddress());
    bzero(frag, kMgmtTxFragmentBytes);
    Ath10k::htcWriteLE32(frag, static_cast<UInt32>(buffers.payload.dmaAddress()));
    Ath10k::htcWriteLE32(frag + 4, length);

    const UInt16 txId = allocateTxIdLocked();
    if (txId == 0xffffu) {
        ++dataTxFailed;
        deferFrame();
        return false;
    }
    const bool secured = portAuthorized && keyPairInstalled > 0;
    const bool eapol = length >= 14 && frame[12] == 0x88 && frame[13] == 0x8e;
    UInt8 dataTid = (portAuthorized && negotiatedWmmValid)
                        ? 0 : Ath10k::kWmiHttTxLegacyDataTid;
    UInt8 *cmd = static_cast<UInt8 *>(buffers.command.virtualAddress());
    const UInt8 *payload = static_cast<const UInt8 *>(buffers.payload.virtualAddress());
    const UInt32 bytes = Ath10k::buildHTTPacket(
        cmd, kMgmtTxCommandBytes, payload, length,
        static_cast<UInt32>(buffers.payload.dmaAddress()),
        static_cast<UInt32>(buffers.fragments.dmaAddress()),
        httEndpoint, mgmtTxSeq++, txId, false, dataTid, secured);
    if (!bytes) {
        ++dataTxFailed;
        deferFrame();
        return false;
    }
    if (!buffers.payload.syncForDevice() || !buffers.fragments.syncForDevice() ||
        !buffers.command.syncForDevice()) {
        ++dataTxFailed;
        joinStatus = "data-tx-sync";
        deferFrame();
        return false;
    }

    auto &slot = dataTxSlots[slotIndex];
    slot = DataTxSlot{};
    slot.id = txId;
    slot.length = length;
    slot.startAbs = mach_absolute_time();
    slot.owned = true;
    OSIncrementAtomic(&dataTxPending);
    httTxId = txId;
    httTxIdCurrent = txId;

    const char *reason = nullptr;
    bool uncertain = false;
    if (!ce4Submit(buffers.command, bytes, &reason, &uncertain)) {
        // doorbell 后失败可能已被固件读取，保留 DMA 直到完成事件。
        if (!uncertain) {
            slot.owned = false;
            OSDecrementAtomic(&dataTxPending);
        }
        ++dataTxFailed;
        joinStatus = reason ? reason : "data-tx-submit";
        if (!uncertain)
            deferFrame();
        return false;
    }
    slot.ceNext = static_cast<UInt16>(httTxNext);

    ++dataTxSubmitted;
    dataTxLastLen = length;
    dataTxLastTid = dataTid;
    dataTxLastFlags = secured ? Ath10k::kWmiHttTxFlagsDataSecured
                              : Ath10k::kWmiHttTxFlagsDataOpen;
    if (secured)
        ++dataTxSecured;
    ic.ic_ac.ac_if.if_timer = 1;
    if (eapol) {
        ++dataTxEapol;
        eapolTxFrameLen = length;
        const UInt32 idx = eapolTxFrameCount % kEapolHist;
        eapolTxFrameLenHist[idx] = length;
        ++eapolTxFrameCount;
        if (length >= 21) {
            eapolTxLastInfo = (static_cast<UInt32>(frame[19]) << 8) |
                              static_cast<UInt32>(frame[20]);
            if (eapolTxLastInfo & 0x0100)
                ++eapolTxMsg2;
        }
    }

    joinStatus = "data-tx-submitted";
    return true;
}

// vdev up 之后重新投递 RX 环：把 0..kHTTRxPosted-1 的缓冲重新写进环，
// 并把索引页写回 kHTTRxPosted。固件在 vdev 未就绪时不会消费主机环，
// 因此 bring-up 那次配置只当占位。
bool Ath10kHal::
repostHttRxRing()
{
    // This optional vdev-up path shares CE4 and httTxBuffer with runtime TX.
    // Serialize the entire ring rewrite + HTT command, not just ce4Submit().
    if (!txQueueLock || !IOLockTryLock(txQueueLock)) {
        joinStatus = "htt-rx-repost-tx-lock";
        return false;
    }

    bool ok = false;
    do {
        // A consumed CE4 descriptor is not enough: its HTT completion may
        // still be outstanding, so keep every TX slot and buffer untouched.
        if (httTxOwned || dataTxPending > 0) {
            joinStatus = "htt-rx-repost-tx-busy";
            break;
        }
        if (!httRxPool.allocated() || !httRxRing.allocated() ||
            !httRxIndex.allocated() || !httTxBuffer.allocated())
            break;

        auto *ring = static_cast<UInt8 *>(httRxRing.virtualAddress());
        bzero(ring, static_cast<size_t>(httRxRing.length()));
        for (UInt32 i = 0; i < Ath10k::kHTTRxPosted; ++i) {
            Ath10k::htcWriteLE32(ring + 4 * i,
                static_cast<UInt32>(httRxPool.dmaAddress() +
                                    static_cast<UInt64>(i) * Ath10k::kHTTRxBufferBytes));
            if (httRxIds)
                httRxIds[i] = static_cast<UInt16>(i);
        }
        httRxReadIdx = 0;
        httRxWriteIdx = Ath10k::kHTTRxPosted;
        Ath10k::htcWriteLE32(static_cast<UInt8 *>(httRxIndex.virtualAddress()),
                             Ath10k::kHTTRxPosted);
        OSSynchronizeIO();
        if (!httRxPool.syncForDevice() || !httRxRing.syncForDevice() ||
            !httRxIndex.syncForDevice())
            break;

        // The lock remains held while httSubmitCommand uses the shared CE4.
        UInt8 *frame = static_cast<UInt8 *>(httTxBuffer.virtualAddress());
        const UInt32 bytes = Ath10k::buildHTTRxRingCfg(
            frame, 64, httEndpoint, mgmtTxSeq++, httRxIndex.dmaAddress(),
            httRxRing.dmaAddress());
        if (!bytes || !httSubmitCommand(bytes, 1200)) {
            ++rxRingReposts;
            break;
        }
        rxPaddrOrdered.clear();
        rxPaddrRefill.clear();
        rxAmsduGroup.clear();
        rxAmsduPeerId = 0xffff;
        rxAmsduVdevId = rxAmsduTid = 0xff;
        httRxOwnership.resetFirmwarePosted();
        ++rxRingReposts;
        IOLog("Ath10kHal: HTT RX ring reposted after vdev start (#%u)\n", rxRingReposts);
        ok = true;
    } while (false);

    IOLockUnlock(txQueueLock);
    return ok;
}

// ---------------------------------------------------------------------------
// M1-d3：HTT RX 环消费
//
// 固件把收到的帧 DMA 进我们投递的缓冲池（1023 × 2048），然后在 CE1 上发
// HTT 类型 1（in-order paddr indication）只告知"本轮填了几帧、状态如何"，
// 缓冲区顺序由 ring 隐式对应。语义照 Ath10kMac 已验证实现：
//   - 消费：id = httRxIds[readIdx]，数据在 pool + id*2048
//   - 回收：ring[writeIdx] = 该缓冲地址，httRxIds[writeIdx] = id，writeIdx++
//   - 处理完把 writeIdx 写回索引页并同步
// ---------------------------------------------------------------------------
void Ath10kHal::
serviceHttRxIndication(const UInt8 *f, UInt32 bytes)
{
    ++rxIndications;
    if (!httRxPool.allocated() || !httRxRing.allocated() || !httRxIds || bytes < 56) {
        ++rxIndBad;
        return;
    }
    // ranges 在高字节；每 range 4 字节 = [msdu 数][状态][保留 2]
    const UInt32 ranges = Ath10k::wmiReadLE32(f + 12) >> 24;
    const UInt32 offset = 56 + ((Ath10k::htcReadLE16(f + 52) + 3u) & ~3u);
    if (ranges == 0 || ranges > 16 || offset + 4 * ranges > bytes) {
        ++rxIndBad;
        return;
    }
    for (UInt32 i = 0; i < ranges; ++i) {
        const UInt32 count = f[offset + 4 * i];
        const UInt32 status = f[offset + 4 * i + 1];
        for (UInt32 n = 0; n < count; ++n)
            serviceOneRxMpdu(status);
    }
}

// HTT 0x12：explicit paddr ownership（固件在真机上选的就是这个模式）
//
// 布局（参考 Ath10kMac 已验证实现）：
//   f+9    标志（bit6 = fragment）
//   f+10   peer id
//   f+14   地址条数
//   f+16   起每 8 字节：[u32 addr][u16 msdu_len][u8 fw_desc][u8 reserved]；fw_desc bit0 = discard
void Ath10kHal::
retryPendingRxPaddr()
{
    if (!httRxPool.allocated() || rxPaddrRefill.poisoned())
        return; // ambiguous producer-index visibility quarantines RX until ring reset

    if (!rxPaddrOrdered.empty()) {
        // One coherent pool sync covers this ordered work list. On failure,
        // retain the exact head and every later entry for the next RX pump.
        if (!httRxPool.syncFromDevice()) {
            ++rxPaddrPoolSyncFailures;
            return;
        }

        Ath10k::RXPendingBuffer item{};
        while (rxPaddrOrdered.peek(item)) {
            ++rxPaddrPendingRetries;
            if (!serviceOneRxPaddr(item.id, item.status, item.msduLength,
                                   item.peerId, item.vdevId, item.tid,
                                   item.lastInIndication))
                break; // not-DONE/uncertain head blocks every later entry
            if (!rxPaddrOrdered.commitHead(item)) {
                ++rxPaddrOwnershipErrors;
                ++rxDropped;
                break;
            }
        }
    }

    // Retry previously queued descriptors even when no new PADDR entry arrived.
    publishPendingRxPaddrRefill();
}

void Ath10kHal::
serviceHttRxPaddr(const UInt8 *f, UInt32 bytes)
{
    ++rxPaddrInds;
    if (!f || bytes < 16 || !httRxPool.allocated()) {
        ++rxIndBad;
        ++rxPaddrOwnershipErrors;
        return;
    }

    Ath10k::RXPaddrHeader indication{};
    if (!Ath10k::parseRXPaddrHeader(f, bytes, indication)) {
        ++rxIndBad;
        return;
    }
    const UInt32 count = indication.count;
    // Count firmware-returned MSDUs once per indication, not on each worker
    // retry (a not-DONE head may be examined by several RX pump iterations).
    rxPaddrMsdus += count;
    if (indication.fragment) {
        ++rxPaddrFragmentInds;
        rxPaddrFragmentDrops += count;
    }
    if (indication.offload) {
        ++rxPaddrOffloadInds;
        rxPaddrOffloadDrops += count;
    }

    // Validate the whole indication before changing any ownership. Linux
    // ath10k removes each returned paddr from its live-buffer lookup; a stale
    // or repeated address must not be delivered or posted a second time.
    UInt16 ids[64]{};
    Ath10k::RXPendingBuffer work[64]{};
    for (UInt32 n = 0; n < count; ++n) {
        Ath10k::RXPaddrEntry entry{};
        if (!Ath10k::parseRXPaddrEntry(f, bytes, n, entry)) {
            ++rxIndBad;
            ++rxPaddrOwnershipErrors;
            ++rxDropped;
            return;
        }
        UInt32 id = 0;
        if (!Ath10k::httRxBufferId(entry.address, httRxPool.dmaAddress(),
                                   Ath10k::kHTTRxPosted, id)) {
            ++rxIndBad;
            ++rxPaddrOwnershipErrors;
            ++rxDropped;
            return;
        }
        ids[n] = static_cast<UInt16>(id);
        const UInt8 status = Ath10k::rxPaddrEntryUnsupported(
            indication.offload, indication.fragment,
            entry.firmwareDescriptor) ? 8u : 1u;
        work[n] = {static_cast<UInt16>(id), status, entry.msduLength,
                   indication.peerId, indication.vdevId, indication.tid,
                   n + 1u == count};
    }

    // Preflight the complete ordered batch before changing ownership. If
    // this invariant fails, mark any genuinely returned buffers host-owned
    // and quarantine them; never dispatch a partial or reordered prefix.
    if (!rxPaddrOrdered.canPushBatch(work, count)) {
        if (httRxOwnership.takeFirmwareBatch(ids, count)) {
            ++rxPaddrPendingDrops;
            rxDropped += count;
        } else {
            ++rxPaddrOwnershipErrors;
            rxDropped += count;
        }
        return;
    }
    if (!httRxOwnership.takeFirmwareBatch(ids, count)) {
        ++rxIndBad;
        ++rxPaddrOwnershipErrors;
        rxDropped += count;
        IOLog("Ath10kHal: HTT PADDR duplicate/stale ownership batch rejected count=%u fw-owned=%u host-owned=%u\n",
              count, httRxOwnership.firmwareOwnedCount(),
              httRxOwnership.hostOwnedCount());
        return;
    }
    // In the serialized RX pump, insertion cannot fail after successful
    // preflight. A violation leaves buffers host-owned and permanently withheld.
    if (!rxPaddrOrdered.pushBatch(work, count)) {
        ++rxPaddrPendingDrops;
        ++rxPaddrOwnershipErrors;
        rxDropped += count;
        return;
    }
    const UInt32 pending = rxPaddrOrdered.count();
    if (pending > rxPaddrPendingHigh)
        rxPaddrPendingHigh = pending;
    retryPendingRxPaddr();
}


bool Ath10kHal::
recycleRxPaddrBuffer(UInt32 id)
{
    if (!rxRecycleEnabled)
        return true;
    if (!httRxRing.allocated() || !httRxIndex.allocated() ||
        !httRxPool.allocated() || !httRxOwnership.isHostOwned(id) ||
        !rxPaddrRefill.push(id)) {
        ++rxPaddrRecycleFailures;
        return false;
    }
    // Queue only. retryPendingRxPaddr() publishes after the ordered RX batch
    // has been processed, keeping DMA ownership changes in one place.
    return true;
}

bool Ath10kHal::
publishPendingRxPaddrRefill()
{
    if (!rxRecycleEnabled || rxPaddrRefill.empty() ||
        rxPaddrRefill.poisoned())
        return false;

    struct Publisher {
        Ath10kDMABuffer &ring;
        Ath10kDMABuffer &index;
        Ath10kDMABuffer &pool;
        UInt16 *ids;

        bool canPublish(const UInt16 *bufferIds, UInt32 count,
                        UInt32 writeIndex, UInt32 ringEntries) const
        {
            return bufferIds && count != 0 && count <= ringEntries &&
                   writeIndex < ringEntries &&
                   ringEntries == Ath10k::kHTTRingEntries &&
                   ring.allocated() && index.allocated() && pool.allocated() &&
                   ring.virtualAddress() && index.virtualAddress() && ids &&
                   ring.length() >= static_cast<UInt64>(ringEntries) * sizeof(UInt32) &&
                   index.length() >= sizeof(UInt32);
        }

        bool writeRing(const UInt16 *bufferIds, UInt32 count,
                       UInt32 writeIndex, UInt32 ringEntries)
        {
            if (!canPublish(bufferIds, count, writeIndex, ringEntries))
                return false;
            auto *entries = static_cast<UInt8 *>(ring.virtualAddress());
            const UInt32 mask = ringEntries - 1u;
            for (UInt32 i = 0; i < count; ++i) {
                const UInt32 slot = (writeIndex + i) & mask;
                const UInt32 id = bufferIds[i];
                Ath10k::htcWriteLE32(
                    entries + static_cast<UInt64>(slot) * sizeof(UInt32),
                    static_cast<UInt32>(pool.dmaAddress() +
                        static_cast<UInt64>(id) * Ath10k::kHTTRxBufferBytes));
                ids[slot] = static_cast<UInt16>(id);
            }
            return true;
        }

        bool syncRing()
        {
            OSSynchronizeIO();
            return ring.syncForDevice();
        }

        bool writeIndex(UInt32 nextIndex)
        {
            Ath10k::htcWriteLE32(static_cast<UInt8 *>(index.virtualAddress()),
                                 nextIndex);
            OSSynchronizeIO();
            return true;
        }

        Ath10k::RXIndexSyncResult syncIndex()
        {
            // IODMACommand exposes only success/failure here. A failed sync
            // cannot prove that firmware did not observe the new producer index.
            return index.syncForDevice()
                ? Ath10k::RXIndexSyncResult::Published
                : Ath10k::RXIndexSyncResult::Uncertain;
        }
    } publisher{httRxRing, httRxIndex, httRxPool, httRxIds};

    const UInt32 queuedBefore = rxPaddrRefill.count();
    if (!Ath10k::publishRXRefillBatch<1023, 64>(
            rxPaddrRefill, httRxOwnership, publisher,
            httRxWriteIdx, Ath10k::kHTTRingEntries)) {
        ++rxPaddrRecycleFailures;
        if (rxPaddrRefill.poisoned())
            IOLog("Ath10kHal: RX refill producer-index visibility uncertain; RX pool processing quarantined until RX ring reset\n");
        return false;
    }

    const UInt32 published = queuedBefore - rxPaddrRefill.count();
    rxPaddrRecycled += published;
    return published != 0;
}

void Ath10kHal::
dropRxAmsduMembers(const Ath10k::RXAMSDUMember *members, UInt32 count)
{
    if (!members || count == 0)
        return;
    ++rxAmsduGroupsDropped;
    rxPaddrNonStandaloneDrops += count;
    rxDropped += count;
    if (rxRecycleEnabled) {
        for (UInt32 i = 0; i < count; ++i)
            recycleRxPaddrBuffer(members[i].id);
    }
}

void Ath10kHal::
discardPendingRxAmsduGroup()
{
    const UInt32 count = rxAmsduGroup.count();
    if (!count) {
        rxAmsduGroup.clear();
        rxAmsduPeerId = 0xffff;
        rxAmsduVdevId = rxAmsduTid = 0xff;
        return;
    }

    Ath10k::RXAMSDUMember members[kRxAmsduMaxMembers]{};
    for (UInt32 i = 0; i < count; ++i) {
        const Ath10k::RXAMSDUMember *member = rxAmsduGroup.member(i);
        if (member)
            members[i] = *member;
    }
    rxAmsduGroup.clear();
    rxAmsduPeerId = 0xffff;
    rxAmsduVdevId = rxAmsduTid = 0xff;
    dropRxAmsduMembers(members, count);
}

UInt32 Ath10kHal::
deliverRxEthernetAmsduGroup()
{
    const UInt32 count = rxAmsduGroup.count();
    if (count < 2 || count > kRxAmsduMaxMembers ||
        !httRxPool.allocated())
        return 0;

    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    if (!(ifp->if_flags & IFF_UP))
        return 0;

    // Allocate and validate the complete group before publishing any packet
    // to BSD. This prevents malformed later members from causing partial RX.
    mbuf_t packets[kRxAmsduMaxMembers]{};
    UInt32 allocated = 0;
    auto *pool = static_cast<UInt8 *>(httRxPool.virtualAddress());

    for (UInt32 i = 0; i < count; ++i) {
        const Ath10k::RXAMSDUMember *member = rxAmsduGroup.member(i);
        if (!member || member->id >= Ath10k::kHTTRxPosted ||
            !httRxOwnership.isHostOwned(member->id))
            break;

        const UInt8 *buf = pool +
            static_cast<UInt64>(member->id) * Ath10k::kHTTRxBufferBytes;
        if (!(Ath10k::wmiReadLE32(buf + 4) & 0x80000000u))
            break;

        const Ath10k::RXMsduBoundary boundary =
            Ath10k::parseRXMsduBoundary(
                Ath10k::wmiReadLE32(buf + Ath10k::kHTTRxMsduEndInfo0Offset));
        if (boundary.first != (i == 0) ||
            boundary.last != (i + 1 == count))
            break;

        const Ath10k::RXDecapFormat format =
            Ath10k::rxDecapFormatFromInfo(Ath10k::wmiReadLE32(buf + 32));
        if (format != Ath10k::RXDecapFormat::Ethernet2 ||
            member->decapFormat != static_cast<UInt8>(format) ||
            !Ath10k::rxPayloadWindowValid(
                member->length, Ath10k::kHTTRxPayloadOffset,
                Ath10k::kHTTRxBufferBytes, 14))
            break;

        unsigned int maxChunks = 1;
        mbuf_t packet = nullptr;
        if (mbuf_allocpacket(MBUF_DONTWAIT, member->length,
                             &maxChunks, &packet) != 0 || !packet) {
            if (packet)
                mbuf_freem(packet);
            break;
        }
        mbuf_setlen(packet, member->length);
        mbuf_pkthdr_setlen(packet, member->length);
        void *dst = mtod(packet, void *);
        if (!dst) {
            mbuf_freem(packet);
            break;
        }
        bcopy(buf + Ath10k::kHTTRxPayloadOffset, dst, member->length);
        packets[allocated++] = packet;
    }

    if (allocated != count) {
        for (UInt32 i = 0; i < allocated; ++i)
            mbuf_freem(packets[i]);
        return 0;
    }

    const UInt64 before = ifp->if_ipackets;
    struct mbuf_list list;
    ml_init(&list);
    for (UInt32 i = 0; i < allocated; ++i)
        ml_enqueue(&list, packets[i]);
    if_input(ifp, &list);
    if (ifp->if_ipackets > before)
        ++rxBsdInput;
    rxMode2Delivered += count;
    return count;
}

bool Ath10kHal::
serviceOneRxPaddr(UInt32 id, UInt32 status, UInt32 msduLength,
                  UInt16 peerId, UInt8 vdevId, UInt8 tid,
                  bool lastInIndication)
{
    rxLastStatus = status;
    if (!httRxOwnership.isHostOwned(id)) {
        ++rxPaddrOwnershipErrors;
        ++rxDropped;
        discardPendingRxAmsduGroup();
        return false;
    }

    auto *pool = static_cast<UInt8 *>(httRxPool.virtualAddress());
    const UInt8 *buf = pool + static_cast<UInt64>(id) * Ath10k::kHTTRxBufferBytes;
    if (!(Ath10k::wmiReadLE32(buf + 4) & 0x80000000u)) {
        ++rxNotDone;
        ++rxPaddrNotDone;
        return false;
    }

    if (status != 1) {
        discardPendingRxAmsduGroup();
        ++rxDropped;
        if (rxRecycleEnabled)
            recycleRxPaddrBuffer(id);
        return true;
    }

    const UInt32 info0 =
        Ath10k::wmiReadLE32(buf + Ath10k::kHTTRxMsduEndInfo0Offset);
    const Ath10k::RXMsduBoundary boundary =
        Ath10k::parseRXMsduBoundary(info0);
    const Ath10k::RXDecapFormat format =
        Ath10k::rxDecapFormatFromInfo(Ath10k::wmiReadLE32(buf + 32));
    if (!Ath10k::rxDecapModeAllowsFormat(Ath10k::kRXDefaultDecapMode, format)) {
        discardPendingRxAmsduGroup();
        ++rxDecapFormatDrops;
        ++rxDropped;
        if (rxRecycleEnabled)
            recycleRxPaddrBuffer(id);
        return true;
    }
    const UInt32 length = msduLength;
    const UInt32 minimumLength =
        format == Ath10k::RXDecapFormat::Ethernet2 ? 14u : 24u;
    const UInt8 *frame = buf + Ath10k::kHTTRxPayloadOffset;

    if (!Ath10k::rxPayloadWindowValid(
            length, Ath10k::kHTTRxPayloadOffset,
            Ath10k::kHTTRxBufferBytes, minimumLength)) {
        discardPendingRxAmsduGroup();
        ++rxDropped;
        if (rxRecycleEnabled)
            recycleRxPaddrBuffer(id);
        return true;
    }

    if (!boundary.first || !boundary.last) {
        if (format == Ath10k::RXDecapFormat::Ethernet2 ||
            format == Ath10k::RXDecapFormat::NativeWifi) {
            // PADDR supplies one peer/vdev/TID for the complete indication.
            // A group must not cross context or indication boundaries.
            if (rxAmsduGroup.count() &&
                (rxAmsduPeerId != peerId || rxAmsduVdevId != vdevId ||
                 rxAmsduTid != tid))
                discardPendingRxAmsduGroup();

            Ath10k::RXAMSDUMember previous[kRxAmsduMaxMembers]{};
            const UInt32 previousCount = rxAmsduGroup.count();
            for (UInt32 i = 0; i < previousCount; ++i) {
                const Ath10k::RXAMSDUMember *member = rxAmsduGroup.member(i);
                if (member)
                    previous[i] = *member;
            }

            const Ath10k::RXAMSDUAppendResult result =
                rxAmsduGroup.append(static_cast<UInt16>(id),
                                    static_cast<UInt16>(length),
                                    static_cast<UInt8>(format),
                                    boundary.first, boundary.last);
            if (result == Ath10k::RXAMSDUAppendResult::Pending) {
                if (previousCount == 0) {
                    rxAmsduPeerId = peerId;
                    rxAmsduVdevId = vdevId;
                    rxAmsduTid = tid;
                    ++rxAmsduGroupsStarted;
                }
                if (lastInIndication)
                    discardPendingRxAmsduGroup();
                return true;
            }

            if (result == Ath10k::RXAMSDUAppendResult::Dropped) {
                if (previousCount)
                    dropRxAmsduMembers(previous, previousCount);
                else
                    ++rxAmsduGroupsDropped;
                rxAmsduPeerId = 0xffff;
                rxAmsduVdevId = rxAmsduTid = 0xff;
                ++rxPaddrNonStandaloneDrops;
                ++rxDropped;
                if (rxRecycleEnabled)
                    recycleRxPaddrBuffer(id);
                return true;
            }

            const UInt32 groupCount = rxAmsduGroup.count();
            if (format == Ath10k::RXDecapFormat::Ethernet2) {
                const UInt32 delivered = deliverRxEthernetAmsduGroup();
                if (delivered == groupCount) {
                    ++rxAmsduGroupsCompleted;
                    rxAmsduMembersDelivered += groupCount;
                    rxDelivered += groupCount;
                } else {
                    ++rxAmsduGroupsDropped;
                    rxPaddrNonStandaloneDrops += groupCount;
                    rxDropped += groupCount;
                }
                if (rxRecycleEnabled) {
                    for (UInt32 i = 0; i < groupCount; ++i) {
                        const Ath10k::RXAMSDUMember *member = rxAmsduGroup.member(i);
                        if (member)
                            recycleRxPaddrBuffer(member->id);
                    }
                }
                rxAmsduGroup.clear();
                rxAmsduPeerId = 0xffff;
                rxAmsduVdevId = rxAmsduTid = 0xff;
            } else {
                // Native-WiFi members lack the full QoS MPDU/security context
                // required by net80211. Never synthesize a replacement header.
                Ath10k::RXAMSDUMember complete[kRxAmsduMaxMembers]{};
                for (UInt32 i = 0; i < groupCount; ++i) {
                    const Ath10k::RXAMSDUMember *member = rxAmsduGroup.member(i);
                    if (member)
                        complete[i] = *member;
                }
                rxAmsduGroup.clear();
                rxAmsduPeerId = 0xffff;
                rxAmsduVdevId = rxAmsduTid = 0xff;
                dropRxAmsduMembers(complete, groupCount);
            }
            return true;
        }

        discardPendingRxAmsduGroup();
        if (format == Ath10k::RXDecapFormat::Raw)
            ++rxPaddrRawDrops;
        else if (format == Ath10k::RXDecapFormat::Ieee8023SnapLlc)
            ++rxPaddrSnapLlcDrops;
        ++rxPaddrNonStandaloneDrops;
        ++rxDropped;
        if (rxRecycleEnabled)
            recycleRxPaddrBuffer(id);
        return true;
    }

    // A standalone MSDU terminates any prior incomplete group but remains
    // independently valid and can be delivered by its own decapsulation path.
    discardPendingRxAmsduGroup();
    if (format == Ath10k::RXDecapFormat::NativeWifi) {
        if (ath10kIsEapolDataFrame(frame, length)) {
            ++rxEapolSeen;
            const UInt32 hdr = ath10kDataHeaderBytes(frame, length);
            if (length >= hdr + 15) {
                eapolRxLastInfo =
                    (static_cast<UInt32>(frame[hdr + 13]) << 8) |
                    static_cast<UInt32>(frame[hdr + 14]);
                if ((eapolRxLastInfo & 0x0080) &&
                    !(eapolRxLastInfo & 0x0100)) {
                    ++eapolRxMsg1;
                    if (length >= hdr + 57)
                        ++eapolAnonceCount;
                    const UInt32 idx = eapolMsg1FrameCount % kEapolHist;
                    eapolMsg1FrameLenHist[idx] = length;
                    ++eapolMsg1FrameCount;
                } else if ((eapolRxLastInfo & 0x0080) &&
                           (eapolRxLastInfo & 0x0100) &&
                           (eapolRxLastInfo & 0x0040)) {
                    ++eapolRxMsg3;
                } else {
                    ++eapolRxOther;
                }
            }
        }
        if (deliverRx80211Frame(frame, length))
            ++rxDelivered;
        else
            ++rxDropped;
    } else if (format == Ath10k::RXDecapFormat::Ethernet2) {
        if (deliverRxEthernetFrame(frame, length))
            ++rxDelivered;
        else
            ++rxDropped;
    } else {
        if (format == Ath10k::RXDecapFormat::Raw)
            ++rxPaddrRawDrops;
        else if (format == Ath10k::RXDecapFormat::Ieee8023SnapLlc)
            ++rxPaddrSnapLlcDrops;
        ++rxDropped;
    }

    if (rxRecycleEnabled)
        recycleRxPaddrBuffer(id);
    return true;
}

void Ath10kHal::
serviceOneRxMpdu(UInt32 status)
{
    ++rxMpdus;
    rxLastStatus = status;
    if (!httRxPool.syncFromDevice()) {
        ++rxDropped;
        return;
    }
    const UInt32 mask = Ath10k::kHTTRingEntries - 1u;
    const UInt32 slot = httRxReadIdx & mask;
    const UInt32 id = httRxIds[slot];
    if (id >= Ath10k::kHTTRxPosted) {
        ++rxDropped;
        return;
    }
    auto *ring = static_cast<UInt8 *>(httRxRing.virtualAddress());
    auto *pool = static_cast<UInt8 *>(httRxPool.virtualAddress());
    const UInt8 *buf = pool + static_cast<UInt64>(id) * Ath10k::kHTTRxBufferBytes;

    bool delivered = false;
    if (status == 1) {
        // DONE 位在 buffer+4 的高位
        if (!(Ath10k::wmiReadLE32(buf + 4) & 0x80000000u)) {
            ++rxNotDone;
        } else {
            const UInt32 length = Ath10k::wmiReadLE32(buf + 24) & 0x3fffu;
            const Ath10k::RXDecapFormat format =
                Ath10k::rxDecapFormatFromInfo(Ath10k::wmiReadLE32(buf + 32));
            const UInt8 *frame = buf + Ath10k::kHTTRxPayloadOffset;
            if (!Ath10k::rxDecapModeAllowsFormat(Ath10k::kRXDefaultDecapMode,
                                                 format)) {
                ++rxDecapFormatDrops;
                ++rxDropped;
            } else if (length >= 24 && length <= Ath10k::kHTTRxBufferBytes - Ath10k::kHTTRxPayloadOffset) {
                if (format == Ath10k::RXDecapFormat::NativeWifi) {
                    // 原生 802.11 帧：直接交给 net80211（它会解封装后 if_input）
                    delivered = deliverRx80211Frame(frame, length);
                } else if (format == Ath10k::RXDecapFormat::Ethernet2) {
                    // Firmware Ethernet-II (DIX) payload goes directly to
                    // BSD 输入，不能丢。参考 itlwm 对 Ethernet RX 走
                    // if_input()，而不是 ieee80211_input()。
                    delivered = deliverRxEthernetFrame(frame, length);
                } else {
                    ++rxDropped;
                }
            } else {
                ++rxDropped;
            }
        }
    } else {
        ++rxDropped;
    }
    if (delivered)
        ++rxDelivered;

    // 回收：该缓冲追加到环尾，并推进索引（M1d90：默认关闭，见 paddr 路径注释）
    if (rxRecycleEnabled) {
        Ath10k::htcWriteLE32(ring + 4 * slot, static_cast<UInt32>(httRxPool.dmaAddress() +
                             static_cast<UInt64>(id) * Ath10k::kHTTRxBufferBytes));
        const UInt32 writeSlot = httRxWriteIdx & mask;
        Ath10k::htcWriteLE32(ring + 4 * writeSlot, static_cast<UInt32>(httRxPool.dmaAddress() +
                             static_cast<UInt64>(id) * Ath10k::kHTTRxBufferBytes));
        httRxIds[writeSlot] = static_cast<UInt16>(id);
        httRxReadIdx = (httRxReadIdx + 1) & mask;
        httRxWriteIdx = (httRxWriteIdx + 1) & mask;
        OSSynchronizeIO();
        if (httRxRing.syncForDevice()) {
            Ath10k::htcWriteLE32(static_cast<UInt8 *>(httRxIndex.virtualAddress()), httRxWriteIdx);
            httRxIndex.syncForDevice();
        }
    }
}

bool Ath10kHal::
deliverRxEthernetFrame(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 14 || length > 2048)
        return false;
    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    if (!(ifp->if_flags & IFF_UP))
        return false;
    unsigned int maxChunks = 1;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, &maxChunks, &m) != 0 || !m)
        return false;
    mbuf_setlen(m, length);
    mbuf_pkthdr_setlen(m, length);
    void *dst = mtod(m, void *);
    if (!dst) {
        mbuf_freem(m);
        return false;
    }
    bcopy(frame, dst, length);
    // Do not blindly trim four bytes here. The HTT Ethernet-II decap path
    // delivers the Ethernet frame as-is; RAW decap is the path that carries
    // an FCS requiring removal, and this HAL currently rejects RAW mode.
    const UInt64 before = ifp->if_ipackets;
    struct mbuf_list ml;
    ml_init(&ml);
    ml_enqueue(&ml, m);
    if_input(ifp, &ml);
    if (ifp->if_ipackets > before)
        ++rxBsdInput;
    ++rxMode2Delivered;
    return true;
}

bool Ath10kHal::
deliverRx80211Frame(const UInt8 *frame, UInt32 length)
{
    // 重入保护：net80211 处理 EAPOL #3 时会同步回调 ath_set_key → WMI 提交，
    // 而 WMI 提交又会在 CE1 上泵包，可能再次给出数据帧。若在这里递归
    // ieee80211_input，就会打断正在进行的四步握手状态机（M1d36 之后偶发的
    // assoc-resp/握手不稳定都可能有这一层因素）。延后到外层返回后再喂。
    if (in80211Input || joinSequenceActive)
        return deferRx80211Frame(frame, length);

    in80211Input = true;
    const bool ok = deliverRx80211FrameNow(frame, length);
    in80211Input = false;
    drainDeferredRxFrames();
    return ok;
}

bool Ath10kHal::
deferRx80211Frame(const UInt8 *frame, UInt32 length)
{
    if (!frame || length == 0 || length > kRxDeferBytes) {
        ++rxDeferredOverflow;
        return false;
    }
    if (rxDeferCount >= kRxDeferMax) {
        ++rxDeferredOverflow;
        return false;
    }
    RxDeferSlot &slot = rxDefer[rxDeferTail];
    slot.length = length;
    bcopy(frame, slot.data, length);
    rxDeferTail = (rxDeferTail + 1) % kRxDeferMax;
    ++rxDeferCount;
    return true;
}

void Ath10kHal::
drainDeferredRxFrames()
{
    while (rxDeferCount > 0) {
        RxDeferSlot &slot = rxDefer[rxDeferHead];
        const UInt32 length = slot.length;
        // 先拷到独立暂存区，再推进头指针：投递过程中若重入并写满环形队列，
        // tail 可能回卷覆盖正在读的 slot。
        bcopy(slot.data, rxDeferScratch, length);
        rxDeferHead = (rxDeferHead + 1) % kRxDeferMax;
        --rxDeferCount;
        in80211Input = true;
        const bool ok = deliverRx80211FrameNow(rxDeferScratch, length);
        in80211Input = false;
        if (ok)
            ++rxDeferredOk;
    }
}

bool Ath10kHal::
deliverRx80211FrameNow(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 24)
        return false;
    if (ic.ic_state <= IEEE80211_S_INIT)
        return false;
    const UInt8 fc0 = frame[0];
    const UInt8 frameType = fc0 & 0x0c;   // 0x00=管理 0x08=数据 0x04=控制
    // M1d70：管理帧必须同样投递。
    //
    // 原来这里写的是 `if ((fc0 & 0x0c) != 0x08) return false;`——只放行数据帧，
    // 于是 HTT RX 上收到的**关联响应、deauth、action 全部被静默丢弃**。
    // 真机现象完全吻合：EAPOL（数据帧）能收到，关联响应永远收不到，
    // net80211 卡在 AUTH 无法进入 RUN，AP 随后 deauth。
    //
    // 对照 itlwm：iwm_rx_frame()/iwx 一律把帧交给 ieee80211_inputm()，
    // 由 net80211 按类型自行分发（hal_iwm/mac80211.cpp:1002、hal_iwx/ItlIwx.cpp:5433），
    // 驱动不做类型过滤。控制帧由固件处理，仍不放行。
    if (frameType != 0x08 && frameType != 0x00)
        return false;
    const bool management = (frameType == 0x00);

    if (management)
        ++rxMgmtFrames;
    else
        ++rxDataFrames;
    const UInt8 rxSubtype = fc0 & 0xf0;
    if (!management && (rxSubtype & 0x40))
        ++rxNullFrames;

    // M1d121：QCA9377 固件在主机侧解密数据帧后通常会把 Protected 位清零。
    // net80211 对 RSN 数据帧的要求是：只要驱动置了 IEEE80211_RXI_HWDEC，
    // 就按"硬件已解密"处理（Protected 位为 0 时认为 IV 已被硬件剥掉，
    // 见 ieee80211_input.c:186-199）。因此 PTK 安装后，非 EAPOL 数据帧
    // 即使 Protected=0 也必须标 HWDEC，否则会被当成明文丢弃
    // （真机 M1d120：rx-data-frames=129、rx-protected=0、BSD Ipkts=0）。
    // M1d138：Protected 位在 **fc1**（frame[1] bit6），此前误读 fc0 & 0x40
    // （那是 QoS subtype 位），导致 rx-protected 恒 0、保护位相关分支失效。
    // 注意 EAPOL msg3 是加密帧且 keyPairInstalled 尚为 0，但它必须走 net80211
    // 的软件解密路径，不能在这里预丢弃——丢弃分支只对非 EAPOL 生效。
    const bool protectedBit = !management && (frame[1] & 0x40) != 0;
    const bool eapol = !management && ath10kIsEapolDataFrame(frame, length);
    if (!management && !eapol) {
        const UInt32 idx = rxSniffCount % kRxSniffSlots;
        rxSniffLen[idx] = length;
        ++rxSniffCount;
    }
    const bool hwDecrypted =
        Ath10k::rxNeedsHwdecFlag(management, eapol, keyPairInstalled > 0);
    const bool protectedFrame = protectedBit || hwDecrypted;
    if (protectedBit) {
        ++rxProtected;
        if (!eapol && !keyPairInstalled) {
            ++rxProtectedDrops;
            return false;
        }
    }
    if (hwDecrypted)
        ++rxHwdec;

    unsigned int maxChunks = 1;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, &maxChunks, &m) != 0 || m == nullptr)
        return false;
    mbuf_setlen(m, length);
    mbuf_pkthdr_setlen(m, length);
    void *dst = mtod(m, void *);
    if (!dst) {
        mbuf_freem(m);
        return false;
    }
    bcopy(frame, dst, length);

    // 固件有时保留 QoS 位却把 QoS Control 两字节剥掉；按 LLC 特征修正，
    // 否则 net80211 会按 26 字节头解析，整个 LLC/SNAP 与 EAPOL 都错位两字节。
    if (!management &&
        ath10kDataHeaderBytes(frame, length) == 24 &&
        ((static_cast<UInt8 *>(dst))[0] & 0x80)) {
        (static_cast<UInt8 *>(dst))[0] &= ~0x80;
        ++rxQosStripped;
    }

    // M1d138（2026-11-29 RX 长度诊断实测）：GTK 解密后的广播数据帧，固件交付格式为
    // 「MAC 头 + 1 字节 IV 残留 + 完整 SNAP」且 fc1 的 Protected 位仍置位。
    // ieee80211_input_hwdecrypt 对 Protected=1 会按「IV 完整」再剥 8 字节，
    // 把 SNAP 一起吃掉，decap 变垃圾丢弃——这正是 DHCP Offer/ARP 已到达驱动
    // 却永远进不了 BSD 的根因。归一化：SNAP 错位 1 字节就左移剥掉残留；
    // Protected 位一并清零，让 hwdecrypt 走「硬件已剥 IV」分支（不剥不校验）。
    // 只动非管理、非 EAPOL 的帧（EAPOL msg3 需保持原样走软件解密）。
    if (!management && !eapol && keyPairInstalled &&
        (static_cast<UInt8 *>(dst))[1] & 0x40) {
        UInt8 *p = static_cast<UInt8 *>(dst);
        const UInt32 h = ath10kDataHeaderBytes(p, length);
        if (h + 8 <= length) {
            if (p[h] == 0xaa && p[h + 1] == 0xaa) {
                // IV 已全剥、SNAP 就位，只是 Protected 忘了清
                p[1] &= static_cast<UInt8>(~0x40);
                ++rxDecapFixups;
            } else if (h + 9 <= length &&
                       p[h + 1] == 0xaa && p[h + 2] == 0x03 &&
                       p[h + 3] == 0 && p[h + 4] == 0 && p[h + 5] == 0) {
                // 头后正好 1 字节 IV 残留：整段左移并清 Protected
                bcopy(p + h + 1, p + h, length - h - 1);
                p[1] &= static_cast<UInt8>(~0x40);
                mbuf_setlen(m, length - 1);
                mbuf_pkthdr_setlen(m, length - 1);
                ++rxDecapFixups;
            }
        }
    }

    struct ieee80211_rxinfo rxi;
    bzero(&rxi, sizeof(rxi));
    if (ic.ic_bss && ic.ic_bss->ni_chan && ic.ic_bss->ni_chan != IEEE80211_CHAN_ANYC) {
        const UInt32 ch = ieee80211_chan2ieee(&ic, ic.ic_bss->ni_chan);
        rxi.rxi_chan = ch <= 255 ? static_cast<uint8_t>(ch) : 0;
    }
    rxi.rxi_rssi = ic.ic_bss ? ic.ic_bss->ni_rssi : 0;
    if (protectedFrame)
        rxi.rxi_flags |= IEEE80211_RXI_HWDEC;

    struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
    struct ieee80211_node *ni = ieee80211_find_rxnode(&ic, wh);
    if (!ni) {
        mbuf_freem(m);
        return false;
    }
    if (eapol) {
        eapolRxLastSuppState = ni->ni_rsn_supp_state;
        eapolRxLastRsnState = (UInt32)ni->ni_rsn_state;
        eapolRxLastNiFlags = ni->ni_flags;
        eapolRxLastNodeIsBss = (ni == ic.ic_bss) ? 1u : 0u;
        eapolRxLastIeeeState = (UInt32)ic.ic_state;
        // M1d132：EAPOL 是否进入 net80211 四步握手状态机的决定因素。
        // 参考 ieee80211_input.c:1126-1142 —— RSNON=0 时 EAPOL 不进
        // ieee80211_eapol_key_input，msg2 永远不会生成。
        eapolRxLastFlags = (UInt32)(ic.ic_flags & 0xffffffffu);
        eapolRxLastProtos = (UInt32)ni->ni_rsnprotos;
        eapolRxLastReplayOk = ni->ni_replaycnt_ok ? 1u : 0u;
        eapolRxLastReplayCnt =
            (UInt32)((UInt64)ni->ni_replaycnt & 0xffffffffu);
        // M1d109：AP 会在关联响应后立刻发 msg1。实测 EAPOL 到达时
        // ni_rsn_supp_state 仍是 INITIALIZE，net80211 会直接丢弃 msg1；
        // 1 Hz 修复对 4 次快速重传来说太晚。这里在交给 net80211 前同步补齐。
        if (ic.ic_state >= IEEE80211_S_AUTH &&
            (ic.ic_flags & IEEE80211_F_RSNON) &&
            forceAutoJoinPsk && autoJoinPmkValid && autoJoinApplied &&
            ni->ni_rsnakms != 0 &&
            !ieee80211_is_8021x_akm((enum ieee80211_akm)ni->ni_rsnakms)) {
            if (!(ni->ni_flags & IEEE80211_NODE_PMK)) {
                bcopy(ic.ic_psk, ni->ni_pmk, IEEE80211_PMK_LEN);
                ni->ni_flags |= IEEE80211_NODE_PMK;
                ++niPmkRepairs;
            }
            if (!(ni->ni_flags & IEEE80211_NODE_RSN_NEW_PTK)) {
                ni->ni_flags |= IEEE80211_NODE_RSN_NEW_PTK;
                ++rsnNewPtkRepairs;
            }
            if (ni->ni_rsn_supp_state == RSNA_SUPP_INITIALIZE) {
                ni->ni_rsn_supp_state = RSNA_SUPP_PTKSTART;
                ++eapolInlineRsnRepairs;
                ++rsnSuppRepairs;
            }
        }
    }
    const UInt64 bsdPacketsBefore = ic.ic_ac.ac_if.if_ipackets;
    ieee80211_input(&ic.ic_ac.ac_if, m, ni, &rxi);
    if (ic.ic_ac.ac_if.if_ipackets > bsdPacketsBefore)
        ++rxBsdInput;
    ieee80211_release_node(&ic, ni);
    if (eapol)
        ++rxEapolDelivered;
    if (management)
        ++rxMgmtDelivered;
    return true;
}

// CE4 提交：与 wmiSubmitCommand 同款"取模比较 + 账本空闲才重同步"，但有界。
bool Ath10kHal::
ce4Submit(Ath10kDMABuffer &command, UInt32 bytes, const char **reason,
          bool *uncertain)
{
    if (uncertain)
        *uncertain = false;
    static constexpr UInt32 kTxCE = 4;
    if (reason)
        *reason = nullptr;
    const UInt32 entries = Ath10k::kCEHostConfig[kTxCE].srcEntries;
    if (!cePipesProgrammed || !httEndpoint || httEndpoint == 0xff ||
        !command.allocated() || !ceSrcRings[kTxCE].allocated() ||
        bytes < Ath10k::kHTCHeaderBytes || bytes > command.length()) {
        if (reason) *reason = "ce4-prerequisite";
        return false;
    }

    Ath10k::CESnapshot snap{};
    if (!Ath10k::readCESnapshot(regs, kTxCE, snap)) {
        if (reason) *reason = "ce4-snapshot";
        return false;
    }
    if (snap.srcWriteIndex == 0xdeadbeefu || snap.ctrl1 == 0xdeadbeefu) {
        if (reason) *reason = "ce4-asleep";
        return false;
    }
    if (!validateBMIPipeStructure(kTxCE, snap)) {
        if (reason) *reason = "ce4-structure";
        return false;
    }

    const UInt32 mask = entries - 1u;
    const UInt32 writeIdx = snap.srcWriteIndex & mask;
    const UInt32 readIdx = snap.currentSrcRead & mask;
    // M1d57：**写 ≠ 读意味着上一条描述符设备还没消费**。
    // 参考实现（Ath10kNetwork.cpp）只有 `snapshot.currentSrcRead == s.txNext`
    // 时才认为该帧结束，之前绝不复用这个 slot。
    // 原来的"重同步到读索引并覆盖"会踩掉设备正要读取的描述符，
    // 真机 M1d55 表现为 4 次提交全部失败（status=2 / 无完成事件）。
    if (writeIdx != readIdx) {
        if (reason) *reason = "ce4-busy";
        return false;
    }
    const UInt32 slot = writeIdx;
    const UInt32 next = Ath10k::ceRingNext(slot, entries);

    auto *ring = reinterpret_cast<Ath10k::CEDescriptor32 *>(
        ceSrcRings[kTxCE].virtualAddress());
    auto *desc = &ring[slot];
    bzero(desc, sizeof(*desc));
    desc->address = static_cast<UInt32>(command.dmaAddress());
    desc->nbytes  = static_cast<UInt16>(bytes);
    desc->flags   = static_cast<UInt16>(httEndpoint << 2);
    OSSynchronizeIO();

    if (!command.syncForDevice() || !ceSrcRings[kTxCE].syncForDevice()) {
        if (reason) *reason = "ce4-sync";
        return false;
    }
    // M1d69：必须记录**本帧**自己的 CE4 索引。
    // 之前只有 httSubmitCommand() 会写 httTxSlot/httTxNext，于是
    // ce4DescriptorConsumed() 拿上一条 HTT 命令的索引去比较，结果恒为假：
    // 在途标志清不掉 → 数据帧被无限跳过（真机 M1d68：data-tx-deferred=17646、
    // data-tx-submitted=0，EAPOL 回复一帧都没发出去）。
    httTxSlot = slot;
    httTxNext = next;

    const UInt32 base = Ath10k::ceBaseAddress(kTxCE);
    UInt32 back = 0xffffffffu;
    if (uncertain)
        *uncertain = true;
    if (!regs.write32(base + Ath10k::kCESrcWriteIndex, next) ||
        !regs.read32(base + Ath10k::kCESrcWriteIndex, back) || back != next) {
        if (reason) *reason = "ce4-doorbell";
        return false;
    }

    UInt32 waited = 0;
    for (;;) {
        OSSynchronizeIO();
        UInt32 srcRead = 0xffffffffu;
        if (!regs.read32(base + Ath10k::kCECurrentSrcRead, srcRead)) {
            if (reason) *reason = "ce4-src-read";
            return false;
        }
        if ((srcRead & mask) == next)
            return true;
        if (waited >= kMgmtTxCeTimeoutMs) {
            if (reason) *reason = "ce4-timeout";
            return false;
        }
        IOSleep(1);
        ++waited;
    }
}

// CE1 上到达的 HTT 消息
void Ath10kHal::
handleHTTMessage(const UInt8 *f, UInt32 bytes)
{
    if (!f || bytes < 12)
        return;
    const UInt8 type = f[8];
    // TX completion mutates shared CE4/DMA ownership state; without its lock,
    // ignore the event rather than racing submit/reclaim paths.
    if ((type == 0x0e || type == 0x07) && !txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        return;
    }
    if (type == 0x0e) {                      // MGMT_TX_COMPLETION
        if (bytes < 20)
            return;
        if (txQueueLock)
            IOLockLock(txQueueLock);
        const UInt32 id = Ath10k::wmiReadLE32(f + 12);
        ++httTxCompletionSeen;
        // The wire field is wider than the firmware's 0..1055 TX-ID space.
        // Never truncate malformed high bits into a valid outstanding ID.
        if (id >= Ath10k::kTxIdModulus ||
            !Ath10k::txCompletionMatches(txSlot(), static_cast<UInt16>(id))) {
            ++httTxCompletionMismatch;
            if (txQueueLock)
                IOLockUnlock(txQueueLock);
            return;
        }
        // Snapshot retry eligibility while txSlot() still represents the
        // completed in-flight frame; ownership is cleared immediately below.
        const bool retryEligible =
            Ath10k::txRetryAllowed(txSlot(), 2) && mgmtRetryLength;
        httTxStatus = Ath10k::wmiReadLE32(f + 16);
        if (mgmtTxStatusHist[0] + mgmtTxStatusHist[1] + mgmtTxStatusHist[2] +
                mgmtTxStatusHist[3] + mgmtTxStatusHist[4] == 0)
            IOLog("Ath10kHal: 首个管理帧完成状态=%u（用于确认 0/1 哪个才是成功）\n",
                  httTxStatus);
        ++mgmtTxStatusHist[httTxStatus < 5 ? httTxStatus : 4];
        httTxComplete = true;
        httTxOwned = false;
        txCe4StallLogged = false;
        if (httTxStatus == 0) {
            ++mgmtTxCompleted;
            if (mgmtTxLastSubtype == 0x00)
                ++mgmtTxCompletedAssoc;     // 关联请求
            else if (mgmtTxLastSubtype == 0xb0)
                ++mgmtTxCompletedAuth;      // 认证请求
            joinStatus = "mgmt-tx-ok";
            mgmtTxFailReason = "none";
        } else {
            ++mgmtTxFailed;
            joinStatus = "mgmt-tx-status";
            mgmtTxFailReason = "completion-status";
            mgmtTxLastStatus = httTxStatus;
            // 参考实现：管理帧发送失败后 250 ms 重试（最多 3 次）
            if (retryEligible) {
                mgmtRetryPending = true;
                mgmtRetryDueAbs = mach_absolute_time() + 250ULL * 1000000ULL;
                scheduleTxService(250);
            }
            IOLog("Ath10kHal: 管理帧完成事件报错 status=%u retry=%u\n",
                  httTxStatus, mgmtRetryCount);
        }
        const bool retryConnectionCleanup = connectionCleanupBlocked;
        if (txQueueLock)
            IOLockUnlock(txQueueLock);
        // A completion may release the last DMA owner that previously blocked
        // connection teardown. Retry it on the serialized join worker rather
        // than issuing WMI teardown commands from the CE1 completion context.
        if (retryConnectionCleanup && !shuttingDown) {
            markConnectionCleanupPending();
            scheduleJoinWork();
        }
        // 在途帧已回收，继续排空队列
        serviceMgmtQueue();
        serviceDataQueue();
        return;
    }
    if (type == 0x03) {
        handlePeerMapMessage(f, bytes);
        return;
    }
    if (type == 0x04) {
        handlePeerUnmapMessage(f, bytes);
        return;
    }
    if (type == 0x01) {                      // RX_IND（in-order）：固件收了帧
        serviceHttRxIndication(f, bytes);
        return;
    }
    if (type == 0x12) {                      // RX_IND（explicit paddr，真机实际使用）
        serviceHttRxPaddr(f, bytes);
        return;
    }
    if (type == 0x0a) {                      // RX_FRAG_IND：独立 legacy 格式，尚未实现
        // Linux ath10k has a dedicated fragment handler which pops an implicit
        // RX-ring buffer and validates RAW format/crypto trailers. This event
        // is not an RX_IND range list; never feed it to serviceHttRxIndication.
        ++rxFragIndications;
        ++rxFragUnsupportedDrops;
        ++rxDropped;
        return;
    }
    if (type == 0x07) {                      // TX_COMPL_IND（数据帧发送完成）
        const UInt32 count = f[10];
        // No data slot can be submitted without txQueueLock. If the lock
        // allocation failed, do not mutate completion accounting or slot
        // ownership without the serialization used by submit/teardown.
        if (!txQueueLock)
            return;
        IOLockLock(txQueueLock);
        // At most kDataTxSlots data descriptors can be outstanding locally.
        // Reject impossible firmware counts before walking the ID array; this
        // also bounds work on a malformed completion indication.
        if (count < 1 || count > kDataTxSlots ||
            bytes < 12u + 2u * count) {
            ++httTxCompletionMismatch;
            joinStatus = "data-tx-completion-count";
            if (txQueueLock)
                IOLockUnlock(txQueueLock);
            return;
        }
        ++httTxCompletionSeen;
        const UInt32 status = f[9] & 0x7;
        for (UInt32 i = 0; i < count; ++i) {
            const UInt16 id = Ath10k::htcReadLE16(f + 12 + 2 * i);
            if (id >= Ath10k::kTxIdModulus) {
                ++httTxCompletionMismatch;
                continue;
            }
            bool matched = false;
            for (UInt32 slotIndex = 0; slotIndex < kDataTxSlots; ++slotIndex) {
                DataTxSlot &slot = dataTxSlots[slotIndex];
                if (!slot.owned || slot.complete || slot.id != id)
                    continue;
                slot.complete = true;
                slot.status = status;
                slot.owned = false;
                OSDecrementAtomic(&dataTxPending);
                dataTxLastStatus = status;
                ++dataTxStatusHist[status < 8 ? status : 7];
                if (status)
                    ++dataTxFailed;
                else
                    ++dataTxCompleted;
                matched = true;
                break;
            }
            if (!matched)
                ++httTxCompletionMismatch;
        }
        ++dataTxAsyncCompletions;
        const bool retryConnectionCleanup = connectionCleanupBlocked;
        if (txQueueLock)
            IOLockUnlock(txQueueLock);
        // Data TX completion can be the final outstanding owner preventing
        // a previously deferred VDEV/peer cleanup from completing.
        if (retryConnectionCleanup && !shuttingDown) {
            markConnectionCleanupPending();
            scheduleJoinWork();
        }
        scheduleTxService();
        return;
    }
    if (type == 0x0b) {                      // SEC_IND：固件对 SET_KEY 的确认
        ++rxPumpEvents;
        ++secIndCount;
        if (bytes >= 20) {
            secIndLastFlags = f[9];
            secIndLastPeer = Ath10k::htcReadLE16(f + 10);
            // 参考实现：pair CCMP=0x86，group TKIP=4，group CCMP=6。
            const UInt32 flags = f[9];
            if (flags == 0x86)
                ++secIndPairCcmp;
            else if (flags == 4)
                ++secIndGroupTkip;
            else if (flags == 6)
                ++secIndGroupCcmp;
            else
                ++secIndOther;
            if (secIndCount <= 4)
                IOLog("Ath10kHal: HTT SEC_IND flags=0x%02x peer=%u len=%u\n",
                      flags, secIndLastPeer, bytes);
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// 运行期 RX 泵：只在连接/关联期间工作（ic_state >= AUTH），有界、可随时退出
// ---------------------------------------------------------------------------
void Ath10kHal::
rxPumpEntry(thread_call_param_t param0, thread_call_param_t)
{
    auto *self = static_cast<Ath10kHal *>(param0);
    if (self)
        self->runRxPump();
}

void Ath10kHal::
startRxPump()
{
    if (!joinEnabled || !stateQueueLock)
        return;

    IOSimpleLockLock(stateQueueLock);
    if (shuttingDown || !attached) {
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    if (rxPumpRunning) {
        // Preserve a new AUTH/RUN start request that races the current pump's
        // exit. The exiting worker will re-enter its ONCE call if still needed.
        rxPumpRestartPending = true;
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    if (!rxCall) {
        IOSimpleLockUnlock(stateQueueLock);
        joinStatus = "rx-pump-thread-unavailable";
        return;
    }
    thread_call_enter(rxCall);
    IOSimpleLockUnlock(stateQueueLock);
}

bool Ath10kHal::
rxPumpIsRunning()
{
    if (!stateQueueLock)
        return false;
    IOSimpleLockLock(stateQueueLock);
    const bool running = rxPumpRunning;
    IOSimpleLockUnlock(stateQueueLock);
    return running;
}

void Ath10kHal::
cancelRxPump()
{
    thread_call_t call = nullptr;
    if (stateQueueLock) {
        IOSimpleLockLock(stateQueueLock);
        call = rxCall;
        rxCall = nullptr;
        rxPumpRestartPending = false;
        IOSimpleLockUnlock(stateQueueLock);
    } else {
        call = rxCall;
        rxCall = nullptr;
        rxPumpRestartPending = false;
    }
    if (call) {
        thread_call_cancel_wait(call);
        thread_call_free(call);
    }
}

void Ath10kHal::
runRxPump()
{
    if (!stateQueueLock)
        return;
    IOSimpleLockLock(stateQueueLock);
    if (shuttingDown || !attached || rxPumpRunning) {
        if (rxPumpRunning)
            rxPumpRestartPending = true;
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    rxPumpRunning = true;
    IOSimpleLockUnlock(stateQueueLock);
    UInt32 idleLoops = 0;
    while (!shuttingDown && ic.ic_state >= IEEE80211_S_AUTH) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent)) {
            ++rxPumpErrors;
            rxPumpLastError = wmiEventStatus ? wmiEventStatus : "rx-pump-error";
            joinStatus = rxPumpLastError;
            IOLog("Ath10kHal: RX 泵退出 reason=%s state=%d crasher=%u\n",
                  rxPumpLastError, (int)ic.ic_state, fwCrashCount);
            break;
        }
        if (gotEvent) {
            ++rxPumpEvents;
            idleLoops = 0;
        } else {
            if (++idleLoops > kRxPumpMaxIdleLoops)
                break;                        // 有界：最多约 60 秒空闲
            // 连接中（AUTH/ASSOC）要低延迟；已进 RUN 后降频，避免 500 Hz 空转。
            // M1d126：四步握手发生在 RUN 之后，密钥没装好前必须保持 2 ms
            // 轮询。20 ms 休眠会让 msg1 处理晚于 AP 的 msg1 重传窗口，
            // msg2 永远慢一代（真机：2×msg1 / 0×msg3，但 MIC 正确）。
            const bool secureHandshake =
                (ic.ic_flags & IEEE80211_F_RSNON) && keyPairInstalled == 0;
            IOSleep((ic.ic_state >= IEEE80211_S_RUN && !secureHandshake)
                        ? 20000
                        : kRxPumpIdleSleepUs);
        }
        // 把这一轮收到的管理帧（auth/assoc/deauth）喂进 net80211
        feedStagedScanFrames();
    }

    IOSimpleLockLock(stateQueueLock);
    rxPumpRunning = false;
    const bool restart = rxPumpRestartPending && !shuttingDown && attached &&
                         joinEnabled && ic.ic_state >= IEEE80211_S_AUTH && rxCall;
    rxPumpRestartPending = false;
    if (restart)
        thread_call_enter(rxCall);
    IOSimpleLockUnlock(stateQueueLock);
}

// 管理帧超时只触发 DMA 保留/事件补泵；数据帧也绝不按时间回收 DMA。
void Ath10kHal::
serviceTxWatchdog()
{
    if (shuttingDown)
        return;
    UInt32 oldestDataMs = 0;
    for (UInt32 i = 0; i < kDataTxSlots; ++i) {
        if (!dataTxSlots[i].owned)
            continue;
        const UInt32 age = static_cast<UInt32>(ath10kElapsedMs(dataTxSlots[i].startAbs));
        if (age > oldestDataMs)
            oldestDataMs = age;
    }
    if (oldestDataMs > dataTxOldestMs)
        dataTxOldestMs = oldestDataMs;
    if (dataTxPending == 0) {
        dataTxStallLogged = false;
        dataTxRecoveryRequested = false;
    } else if (dataTxPending > 0 && oldestDataMs >= 5000 && !dataTxStallLogged) {
        dataTxStallLogged = true;
        dataTxRecoveryRequested = true;
        joinStatus = "data-tx-completion-timeout";
        IOLog("Ath10kHal: 数据 TX 超过 5 s 无完成事件，保留 DMA 槽（pending=%d）\n",
              dataTxPending);
    }
    if (httTxOwned && ath10kElapsedMs(httTxStartAbs) >= 400)
        scheduleTxService();
}

void Ath10kHal::
txServiceEntry(thread_call_param_t p0, thread_call_param_t)
{
    auto *self = static_cast<Ath10kHal *>(p0);
    if (self)
        self->runTxService();
}

void Ath10kHal::
runTxService()
{
    // THREAD_CALL_OPTIONS_ONCE coalesces entries, but keep the running guard
    // explicit and synchronized: an overlapping callback records one rerun
    // instead of racing the worker's shared state or silently losing a wakeup.
    if (!stateQueueLock)
        return;
    IOSimpleLockLock(stateQueueLock);
    if (shuttingDown) {
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    if (txWorkRunning) {
        txWorkRerunPending = true;
        IOSimpleLockUnlock(stateQueueLock);
        return;
    }
    txWorkRunning = true;
    IOSimpleLockUnlock(stateQueueLock);
    if (!txQueueLock) {
        joinStatus = "tx-queue-lock-unavailable";
        IOSimpleLockLock(stateQueueLock);
        txWorkRunning = false;
        const bool rerun = txWorkRerunPending && !shuttingDown;
        txWorkRerunPending = false;
        IOSimpleLockUnlock(stateQueueLock);
        if (rerun)
            scheduleTxService();
        return;
    }
    ++txServiceRuns;

    // Read management ownership under the same lock used by completion and
    // submit paths. The result is only a scheduling hint; critical transitions
    // are revalidated again after acquiring the lock.
    auto managementTxOwned = [this]() {
        IOLockLock(txQueueLock);
        const bool owned = httTxOwned;
        IOLockUnlock(txQueueLock);
        return owned;
    };
    auto managementRetryReady = [this]() {
        IOLockLock(txQueueLock);
        const bool ready = mgmtRetryPending && !httTxOwned &&
                           mach_absolute_time() >= mgmtRetryDueAbs;
        IOLockUnlock(txQueueLock);
        return ready;
    };

    // 1) 先补泵 CE1：完成事件可能只是因为在途时没人收（M1d48 之前的同步等待
    //    顺带承担了这件事，改成异步后必须由这里兜住）。
    for (UInt32 i = 0; i < 2 && (managementTxOwned() || dataTxPending > 0); ++i) {
        bool gotEvent = false;
        if (!wmiPumpOnce(gotEvent))
            break;
        if (!gotEvent)
            break;
    }

    // M1d95：关联响应丢失时的定向重发（scanTick 只置位，这里在 txCall 上发送）。
    if (assocRetryWanted && !managementTxOwned() && assocRetryEnabled && !joinAssocVariants &&
        ic.ic_state == IEEE80211_S_ASSOC && !assocRespSeen &&
        assocOriginalLength >= 28 &&
        assocOriginalLength <= sizeof(assocOriginalBuffer) &&
        assocTxCount < 3 && txFrameBuffer.allocated()) {
        if (txQueueLock && !IOLockTryLock(txQueueLock)) {
            scheduleTxService();
        } else {
            // The outer predicate is only a hint; another TX entry may have
            // acquired the lock and submitted a frame before this worker did.
            if (httTxOwned || mgmtRetryPending) {
                scheduleTxService();
            } else {
                assocRetryWanted = false;
                auto *w = static_cast<UInt8 *>(txFrameBuffer.virtualAddress());
                bcopy(assocOriginalBuffer, w, assocOriginalLength);
                assocLastTxTick = scanTickCount;
                ++assocTxCount;
                IOLog("Ath10kHal: 关联请求定向重发 #%u len=%u\n",
                      assocTxCount, assocOriginalLength);
                (void)submitMgmtFrameOnce(
                    static_cast<const UInt8 *>(w), assocOriginalLength, true);
            }
            if (txQueueLock)
                IOLockUnlock(txQueueLock);
        }
    }

    // 2) 管理帧超时只用于识别停滞并继续补泵，不代表可以回收 DMA。
    //    数据帧的 Payload/Fragment/Command 同样必须等 HTT TX_COMPL。
    bool managementStall = false;
    if (managementTxOwned()) {
        if (txQueueLock)
            IOLockLock(txQueueLock);
        if (httTxOwned) {
            const Ath10k::TxSlot slot = txSlot();
            const UInt32 age = static_cast<UInt32>(ath10kElapsedMs(httTxStartAbs));
            if (Ath10k::txShouldReclaim(slot, age, 600)) {
                // CE4 source-descriptor consumption only means the copy engine
                // fetched the HTT command. It is NOT the HTT TX completion event:
                // firmware may still be reading the payload/fragment DMA buffers.
                // Therefore neither CE4 consumption nor elapsed time can release
                // httTxOwned. Keep every management TX buffer pinned until the
                // matching HTT completion arrives or a confirmed target reset
                // provides a separate DMA-quiescence barrier.
                managementStall = true;
                if (!ce4DescriptorConsumed()) {
                    ++txCe4Stalls;
                    if (age >= 3000 && !txCe4StallLogged) {
                        txCe4StallLogged = true;
                        joinStatus = "ce4-descriptor-stalled";
                        ++mgmtTxTimeouts;
                        IOLog("Ath10kHal: CE4 描述符 %u 超过 3 s 未被消费；保留 DMA 所有权，等待设备复位\n",
                              httTxNext);
                    }
                } else if (age >= 3000 && !txCe4StallLogged) {
                    txCe4StallLogged = true;
                    joinStatus = "htt-tx-completion-stalled";
                    ++mgmtTxTimeouts;
                    IOLog("Ath10kHal: CE4 已消费管理帧命令但超过 3 s 未收到 HTT 完成事件；仍保留 payload/fragment/command DMA\n");
                }
            }
        }
        if (txQueueLock)
            IOLockUnlock(txQueueLock);
    }
    if (managementStall)
        goto txServiceDone;

    // 4) 到期重发（此时 CE4 已确认空闲）
    if (managementRetryReady()) {
        if (txQueueLock && !IOLockTryLock(txQueueLock)) {
            scheduleTxService();
        } else {
            // Revalidate after acquiring txQueueLock. A management frame may
            // have been submitted after the outer, lock-free predicate.
            if (httTxOwned) {
                scheduleTxService();
            } else if (mgmtRetryPending &&
                       mach_absolute_time() >= mgmtRetryDueAbs) {
                mgmtRetryPending = false;
                ++mgmtRetryCount;
                ++mgmtTxAsyncRetries;
                ++mgmtRetryDeferred;
                if (submitMgmtFrameOnce(mgmtRetryBuffer, mgmtRetryLength, true)) {
                    ++mgmtTxRetries;
                } else {
                    mgmtTxFailReason = "retry-submit";
                    // A definite pre-submit failure leaves no firmware ownership.
                    // Keep the cached frame and retry within the same two-attempt
                    // budget; an uncertain CE4 submit remains owned and is handled
                    // by the normal completion/watchdog path instead.
                    if (!httTxOwned && mgmtRetryLength && mgmtRetryCount < 2) {
                        mgmtRetryPending = true;
                        mgmtRetryDueAbs = mach_absolute_time() + 250ULL * 1000000ULL;
                        scheduleTxService(250);
                    }
                }
            }
            if (txQueueLock)
                IOLockUnlock(txQueueLock);
        }
    }

txServiceDone:
    // Keep the execution guard through queue servicing. Clearing it before
    // serviceMgmtQueue()/serviceDataQueue() would let a concurrently entered
    // callback overlap those final submissions with a second worker body.
    // Any entry during this tail section is coalesced into rerunPending.
    // A timed-out management frame remains DMA-owned. Keep polling for its
    // completion/watchdog path instead of rescheduling queues or allowing a
    // new submission while the shared management buffers are pinned.
    if (managementStall) {
        if (!shuttingDown)
            scheduleTxService(1000);
    } else {
        serviceMgmtQueue();
        serviceDataQueue();
    }
    IOSimpleLockLock(stateQueueLock);
    txWorkRunning = false;
    const bool rerunTxWorker = txWorkRerunPending && !shuttingDown;
    txWorkRerunPending = false;
    IOSimpleLockUnlock(stateQueueLock);
    if (rerunTxWorker)
        scheduleTxService();
}

void Ath10kHal::
ath_watchdog(struct _ifnet *ifp)
{
    auto *self = static_cast<Ath10kHal *>(ifp->if_softc);
    if (!self || !self->txQueueLock)
        return;
    if (!IOLockTryLock(self->txQueueLock))
        return;
    self->serviceTxWatchdog();
    if (self->txQueueLock)
        IOLockUnlock(self->txQueueLock);
}

// ---------------------------------------------------------------------------
// ItlHalService 接口
// ---------------------------------------------------------------------------
bool Ath10kHal::
attach(IOPCIDevice *device)
{
    pciNub         = device;
    attached       = false;
    bar0Map        = nullptr;
    hardwareProbed = false;
    hardwareStatus = "not-started";
    chipId         = 0xffffffffu;
    chipRevision   = 0xff;
    hwCandidate    = nullptr;
    chipIdAttempts = 0;
    pciDeviceId    = 0;
    pcieCapOffset  = 0;
    pcieLinkControlBefore = 0xffff;
    pcieLinkControlAfter  = 0xffff;
    aspmDisabled   = false;
    wakeAsserted   = false;
    rtcStateBefore = 0xffffffffu;
    rtcStateAfter  = 0xffffffffu;
    wakeDelayUs    = 0;
    wakeSucceeded  = false;
    wakeRetries    = 0;
    targetAwake    = false;
    lastRtcState   = 0xffffffffu;
    lastRtcReadable = false;
    globalResetBefore = 0xffffffffu;
    globalResetAfter  = 0xffffffffu;
    coldResetDone  = false;
    ringsAllocated = false;
    ringsFailure   = "not-run";
    ceConfiguredCount  = 0;
    ceVerifiedCount    = 0;
    cePipeInitPassCount = 0;
    cePipesProgrammed   = false;
    cePipesMayBeActive   = false;
    warmResetDone = false;
    warmResetControlBefore = 0xffffffffu;
    warmResetControlAfter  = 0xffffffffu;
    warmSI0Ok = warmCPU1Ok = warmCPU2Ok = warmLFok = warmCEok = false;
    warmInit1Ms = warmInit2Ms = 0;
    warmIndicator1 = warmIndicator2 = 0xffffffffu;
    postWarmChipId = 0xffffffffu;
    chipStableAfterWarm = false;
    ceDiagOk = false;
    ceDiagPoisoned = false;
    ceDiagCoreCtrl = 0xffffffffu;
    ceDiagPCIeStateAddress  = 0xffffffffu;
    ceDiagPipeCfgAddress    = 0xffffffffu;
    ceDiagServiceMapAddress = 0xffffffffu;
    ceDiagConfigFlags       = 0xffffffffu;
    ceDiagTransactions      = 0;
    initConfigOk = false;
    initConfigOrigFlags = initConfigNewFlags = 0xffffffffu;
    initConfigOrigEarlyAlloc = initConfigNewEarlyAlloc = 0xffffffffu;
    initConfigOrigFlag2 = initConfigNewFlag2 = 0xffffffffu;
    initConfigBanks = 0;
    cpuWoken = false;
    coreCtrlBeforeWake = coreCtrlAfterWake = 0xffffffffu;
    bmiTransferUncertain = false;
    bmiTimedOut = false;
    bmiOk = false;
    bmiTargetLength = bmiTargetVersion = bmiTargetType = 0;
    bmiPrereqOk = false;
    hiBoardData = hiBoardDataInit = hiEarlyAlloc = 0xffffffffu;
    hiInterconnect = hiOptionFlag2 = hiCalData = 0xffffffffu;
    pllOk = false;
    bootHIOk = false;
    bootHIOptionBefore = bootHIOptionApplied = 0xffffffffu;
    hiWordsWritten = 0;
    payloadProfile = nullptr;
    pciSubVendorId = pciSubDeviceId = 0;
    payloadSelected = false;
    boardWriteOk = boardVerifyOk = false;
    boardBytes = 0;
    boardUploadOk = false;
    otpAttempted = otpStreamStarted = otpStreamClosed = otpExecuteAttempted = false;
    otpWireBytesSent = otpLZDataCommands = 0;
    otpDownloadOk = otpExecuteOk = otpResultAccepted = false;
    otpResult = 0xffffffffu;
    otpStatus = "not-run";
    fwAttempted = fwStreamStarted = fwStreamClosed = false;
    fwWireBytesSent = fwLZDataCommands = 0;
    fwDownloadOk = fwReadbackOk = false;
    fwReadbackBytes = fwVerifiedSegments = 0;
    fwFailedSegment = 0xffffffffu;
    fwPostVersion = fwPostType = 0xffffffffu;
    fwStatus = "not-run";
    uartDisabled = preDoneHIVerified = false;
    bootHIOptionAfterDownload = 0xffffffffu;
    bmiClosed = doneAttempted = doneSent = false;
    htcRxPosted = htcRxOwned = htcRxCompleted = htcReadyOk = false;
    htcRxSlot = htcRxNext = htcRxRead = htcRxWrite = 0xffffffffu;
    htcRxBytes = htcWaitMs = 0;
    htcFwIndicator = 0xffffffffu;
    htcPrefixBytes = 0;
    bzero(htcPrefix, sizeof(htcPrefix));
    bzero(&htcReady, sizeof(htcReady));
    htcStatus = "not-run";
    htcParseError = "none";

    // M1-a / M1-b1 / M1-b2 状态：探测前必须全部干净，
    // 否则 ioreg 会把上一次（或未执行阶段）的残值当成结果。
    htcServicesOk = false;
    htcServiceStatus = "not-run";
    wmiEndpoint = httEndpoint = 0xff;
    wmiMaxMessageSize = httMaxMessageSize = 0;
    htcCtrlTxCount = htcCtrlRxCount = 0;
    htcCtrlLastWaitMs = 0;
    runtimeRxSlot = runtimeRxNext = 0xffffffffu;
    bzero(htcPacketScratch, sizeof(htcPacketScratch));
    wmiRxSlot = wmiRxNext = 0xffffffffu;
    wmiRxArmed = false;
    wmiRxPoisoned = false;
    runtimeRxArmed = false;
    runtimeRxPoisoned = false;
    wmiRxBytes = wmiEventId = wmiWaitMs = 0;
    setupCompleteSent = false;
    wmiServiceAvailable = false;
    wmiServiceReady = false;
    wmiServiceBits = 0;
    bzero(wmiServiceBitmap, sizeof(wmiServiceBitmap));
    bzero(wmiServiceBitmapFull, sizeof(wmiServiceBitmapFull));
    wmiServiceBitmapPresent = false;
    wmiFwBuild = 0;
    bzero(wmiAbi, sizeof(wmiAbi));
    wmiAbiPresent = false;
    wmiRfChains = 0;
    wmiMemoryRequests = 0;
    bzero(wmiRegCaps, sizeof(wmiRegCaps));
    wmiRegCapsPresent = false;
    wmiEvtPrefixBytes = 0;
    bzero(wmiEvtPrefix, sizeof(wmiEvtPrefix));
    wmiStatus = "not-run";
    wmiParseError = "none";
    wmiEventStatus = "not-run";
    wmiCreditsReady = false;
    wmiCredits = Ath10k::WMICreditState();
    wmiEvent.reset();
    wmiBoot.reset();
    wmiInitOk = false;
    wmiReadyEventReceived = false;
    wmiReadyStatus = 0xffffffffu;
    wmiInitTxBytes = wmiInitWaitMs = 0;
    wmiHostMemoryCount = wmiHostMemoryBytes = 0;
    wmiVdevOk = false;
    wmiVdevTxConsumed = false;
    wmiVdevTxBytes = wmiVdevWaitMs = 0;
    wmiSeq = 0;
    wmiTxSlot = wmiTxNext = 0xffffffffu;
    wmiTxOwned = false;
    wmiTxConsumed = false;
    wmiTxPoisoned = false;
    wmiTxSrcWrite = wmiTxSrcRead = 0xffffffffu;
    wmiTxSrcWriteRaw = wmiTxSrcReadRaw = 0xffffffffu;
    ce3Resyncs = 0;
    ce3StaleRecoveries = 0;
    wmiTxFail = "none";
    fwIndicator = 0xffffffffu;
    fwIndicatorBaseline = 0xffffffffu;
    firmwareCrash = false;
    bzero(targetMac, sizeof(targetMac));
    targetMacValid = false;
    wmiInitStatus = "not-run";
    wmiVdevStatus = "not-run";

    // M1-c2 HTT RX
    httSetupOk = false;
    httSetupStage = 0;
    httSetupStatus = "not-run";
    httVersionReceived = false;
    httVersionMajor = httVersionMinor = 0;
    httMessages = 0;
    httLastType = 0xffu;
    httLastPrefixBytes = 0;
    bzero(httLastPrefix, sizeof(httLastPrefix));
    httRxRingPosted = 0;
    httSeq = 0;
    httTxSlot = httTxNext = 0xffffffffu;
    httTxConsumed = false;

    // M1-c1 扫描
    pdevSetupOk = false;
    scanSetupOk = false;
    scanOk = false;
    scanStarted = false;
    scanCompleted = false;
    scanEvents = scanMgmtFrames = 0;
    scanReason = 0xffffffffu;
    scanLastFreq = 0;
    scanWaitMs = 0;
    scanBssCount = 0;
    pdevSetupStatus = "not-run";
    scanStatus = "not-run";
    scanInfo = Ath10k::WMIScanInfo();
    bzero(scanBss, sizeof(scanBss));
    scanEvStarted = scanEvCompleted = scanEvBssChan = 0;
    scanEvForeignChan = scanEvOther = 0;
    ce1Frames = ce1LastEndpoint = ce1LastBytes = 0;

    // M1-c3 扫描 → net80211
    defaultNewState = nullptr;
    scanCall = nullptr;
    scanTimer = nullptr;
    scanWorkQueued = false;
    scanWorkRunning = false;
    scanWorkRerun = false;
    scanDisabled = false; // refport: 允许系统请求扫描
    scanSelfFused = false;
    lastWclScanSeq = 0;
    scanTickCount = 0;
    scanRequestedPrev = false;
    wclScanSeenTick = 0;
    wclScanWatchdogDone = false;
    scanWatchdogDone = 0;
    joinStateSinceTick = 0;
    joinStateWatchdogResets = 0;
    runKeyWatchdogResets = 0;
    ifRunningRepairs = 0;
    scanNextAllowedTick = 0;
    scanFailStreak = 0;
    scanRoundStartTick = 0;
    scanBudget = Ath10k::ScanRequestBudget{};
    scanRounds = 0;
    scanFeedAttempts = 0;
    scanFeedOk = 0;
    scanFeedSkipped = 0;
    scanNodes = 0;
    scanDoneEvents = 0;
    scanFeedStatus = "not-run";
    scanStageCount = 0;
    scanStageOverflow = 0;
    bzero(scanStage, sizeof(scanStage));
    driverReadySent = false;

    // M1-d 连接
    joinEnabled = true;  // refport: 允许 WCL 连接请求
    if (!joinLock)
        joinLock = IOLockAlloc();
    joinLockWaits = joinLockFails = 0;
    joinSequenceActive = false;
    // TX 队列串行锁：串行化三个入口对 CE4 唯一在途槽的争用
    if (!txQueueLock)
        txQueueLock = IOLockAlloc();
    txQueueLockSkips = 0;
    connectionCleanupActive = false;
    connectionCleanupBlocked = false;
    if (!stateQueueLock)
        stateQueueLock = IOSimpleLockAlloc();
    if (!wmiPumpStateLock)
        wmiPumpStateLock = IOSimpleLockAlloc();
    pendingStates.clear();
    joinWorkCall = nullptr;
    joinWorkRunning = false;
    joinWorkRerunPending = false;
    joinWorkRuns = 0;
    txWorkRunning = false;
    txWorkRerunPending = false;
    joinCompleteSkips = 0;
    joinStateDrops = 0;
    // Preallocate the single ONCE join worker before attach publishes the
    // interface. Runtime producers only enter this stable handle; they never
    // allocate a candidate that could outlive detach's scheduling lock.
    joinWorkCall = thread_call_allocate_with_options(
        joinWorkEntry, this, THREAD_CALL_PRIORITY_USER, THREAD_CALL_OPTIONS_ONCE);
    if (!joinWorkCall)
        IOLog("Ath10kHal: JOIN worker thread_call allocation failed\n");
    // TX 超时恢复用的 thread_call（对齐 itlwm：watchdog 里不做重活）
    if (!txCall) {
        txCall = thread_call_allocate_with_options(txServiceEntry, this,
                                                   THREAD_CALL_PRIORITY_USER,
                                                   THREAD_CALL_OPTIONS_ONCE);
        if (!txCall)
            IOLog("Ath10kHal: TX service thread_call 分配失败\n");
    }
    for (UInt32 i = 0; i < kJoinCmdSlots; ++i)
        joinCmdAttempts[i] = joinCmdFails[i] = 0;
    joinLastCmd = "none";
    joinLastCmdOk = false;
    joinEndScanCalls = 0;
    joinPostEndScanState = 0xff;
    joinHistCount = 0;
    bzero(joinHist, sizeof(joinHist));
    joinStatus = "not-run";
    joinCommands = 0;
    joinCommandFails = 0;
    joinStage = 0;
    mgmtTxSubmitted = mgmtTxCompleted = mgmtTxFailed = mgmtTxDropped = 0;
    dataTxSubmitted = dataTxCompleted = dataTxFailed = dataTxDropped = 0;
    dataTxPending = 0;
    dataTxSlotDrops = 0;
    dataTxOldestMs = 0;
    dataTxStallLogged = false;
    dataTxRecoveryRequested = false;
    for (UInt32 i = 0; i < kDataTxSlots; ++i)
        dataTxSlots[i] = DataTxSlot{};
    dataTxLastStatus = 0;
    dataTxLastLen = 0;
    bzero(dataTxStatusHist, sizeof(dataTxStatusHist));
    dataTxEapol = 0;
    httRxReadIdx = httRxWriteIdx = 0;
    rxIndications = rxMpdus = rxDelivered = rxDropped = 0;
    rxIndBad = rxNotDone = rxMode2Drops = rxMode2Delivered = 0;
    rxDecapFormatDrops = 0;
    rxLastStatus = 0xffffffffu;
    rxRingReposts = 0;
    rxPaddrInds = rxPaddrMsdus = 0;
    rxPaddrRawDrops = rxPaddrSnapLlcDrops = 0;
    rxPaddrNonStandaloneDrops = 0;
    rxPaddrFragmentInds = rxPaddrFragmentDrops = 0;
    rxPaddrOffloadInds = rxPaddrOffloadDrops = 0;
    rxFragIndications = rxFragUnsupportedDrops = 0;
    rxPaddrOwnershipErrors = rxPaddrNotDone = rxPaddrRecycled = 0;
    rxPaddrRecycleFailures = 0;
    rxPaddrPoolSyncFailures = 0;
    rxPaddrOrdered.clear();
    rxPaddrRefill.clear();
    rxPaddrPendingRetries = rxPaddrPendingDrops = rxPaddrPendingHigh = 0;
    rxAmsduGroup.clear();
    rxAmsduPeerId = 0xffff;
    rxAmsduVdevId = rxAmsduTid = 0xff;
    rxAmsduResetPending = false;
    rxAmsduGroupsStarted = rxAmsduGroupsCompleted = 0;
    rxAmsduGroupsDropped = rxAmsduMembersDelivered = 0;
    lastScanRoundEndTick = 0;
    fastScanCompletions = 0;
    scanNodeClears = 0;
    lastVdevStartChannel = 0;
    lastVdevStartFreq = 0;
    lastVdevStartPhyMode = 0;
    authFrameLen = 0;
    authFrameCount = 0;
    vdevStartReplied = false;
    vdevStartStatus = 0xffffffffu;
    vdevStopIssued = false;
    vdevStopReplied = false;
    vdevStopReplyEvents = 0;
    peerMapped = false;
    peerId = 0xffff;
    peerVdevId = 0xff;
    bzero(peerMapMac, sizeof(peerMapMac));
    peerMapMacValid = false;
    peerReused = 0;
    peerCacheUsed = 0;
    peerMapTracker.clear();
    peerDeleteAwaitingUnmap = false;
    bzero(peerDeleteMac, sizeof(peerDeleteMac));
    peerDeleteVdevId = 0xff;
    httPeerMapRejected = 0;
    httPeerUnmapCount = 0;
    httPeerUnmapUnknown = 0;
    peerUnmapWaits = peerUnmapTimeouts = 0;
    vdevStartIssued = false;
    vdevStarted = false;
    vdevDownDone = false;
    peerCreateIssued = false;
    peerCreated = false;
    cleanupPending = false;
    bzero(peerCacheMac, sizeof(peerCacheMac));
    dot11TxSeq = 0;
    httPeerMapCount = 0;
    scanStopSends = 0;
    scanStopOk = 0;
    scanStopWaits = 0;
    scanStopTimeouts = 0;
    scanAbortRequested = false;
    txCe4Stalls = 0;
    txCe4StallLogged = false;
    mgmtTxDeferred = 0;
    rxMgmtFrames = 0;
    wmiPumpCalls = 0;
    wmiPumpGate = Ath10k::PumpGate();
    wmiPumpBusySkips = 0;
    wmiFramesRead = 0;
    wmiCreditRecords = 0;
    wmiCreditForeign = 0;
    wmiCreditMalformed = 0;
    wmiCreditApplied = 0;
    ce1CreditApplied = 0;
    ce1CreditRecords = 0;
    wmiCreditRejects = 0;
    wmiLastCost = 0;
    wmiLastFrameBytes = 0;
    wmiLastAvailable = 0;
    wmiLastOutstanding = 0;
    wmiParseLastError = "none";
    rxMgmtDelivered = 0;
    dataTxDeferred = 0;
    dataSkipHead = dataSkipTail = dataSkipCount = dataSkipDrops = 0;
    eapolPrioritySends = 0;
    dataTxHeldForHandshake = 0;
    echoBarrierOk = false;
    wmiEchoStatus = "not-run";
    wmiEchoSeq = 0xff;
    wmiEchoReplies = 0;
    wmiEchoReplySeen = false;
    wmiEchoReplyEarly = 0;
    wmiEchoReplyLate = 0;
    wmmSends = 0;
    rsnFixups = 0;
    rsnChosenGroup = 0;
    assocRsnLen = 0;
    assocFrames = 0;
    apHtCapsLen = 0;
    assocHtCapsLen = 0;
    assocHeadLen = 0;
    mgmtTxCompletedAuth = 0;
    mgmtTxCompletedAssoc = 0;
    mgmtTxLastSubtype = 0xff;
    assocPrivacyFixups = 0;
    autoJoinApplied = false;
    autoJoinPmkValid = false;
    forceAutoJoinPsk = true;
    autoJoinPskReasserts = 0;
    bzero(autoJoinPmk, sizeof(autoJoinPmk));
    bzero(mgmtTxStatusHist, sizeof(mgmtTxStatusHist));
    mgmtTxLastLen = 0;
    mgmtTxLastDescBytes = 0;
    bzero(apHtCaps, sizeof(apHtCaps));
    bzero(assocHtCaps, sizeof(assocHtCaps));
    bzero(assocHead, sizeof(assocHead));
    bzero(assocRsn, sizeof(assocRsn));
    wmmFromAp = false;
    negotiatedWmmValid = false;
    bzero(negotiatedWmm, sizeof(negotiatedWmm));
    peerStateEvents = 0;
    peerStateFlags = 0;
    peerAssocCreditOk = false;
    mgmtRetryDeferred = 0;
    mgmtRetryPending = false;
    mgmtRetryDueAbs = 0;
    joinPeerAssocPrepare = false;
    joinAssocVariants = false;
    joinPeerAssocAuthorize = true;
    joinTxPowerHalfDbm = 30;
    rxRecycleEnabled = false;
    joinConnectionBarrier = false;
    connectionBarrierOk = false;
    connectionBarrierStatus = "not-run";
    connectionBarrierReplies = 0;
    assocRetryEnabled = true;
    assocRespSeen = false;
    assocRetryWanted = false;
    wmiEventRawBytes = 0;
    bzero(wmiEventRaw, sizeof(wmiEventRaw));
    bzero(authFramePrefix, sizeof(authFramePrefix));
    keyInstalled = keyPairInstalled = keyGroupInstalled = keyFails = 0;
    keyCalls = 0;
    keyCreditRetries = 0;
    keyLastCipher = keyLastGroup = keyLastLen = keyLastIndex = 0;
    // M1d43：四步握手/数据面新增状态
    portAuthorized = false;
    peerAuthorizeSends = peerAuthorizeFails = 0;
    rxDataFrames = rxEapolSeen = rxEapolDelivered = rxMode2Eapol = 0;
    eapolRxMsg1 = eapolRxMsg3 = eapolRxOther = 0;
    eapolRxLastInfo = 0;
    eapolRxLastSuppState = eapolRxLastRsnState = 0;
    eapolRxLastNiFlags = 0;
    eapolRxLastNodeIsBss = 0;
    eapolRxLastIeeeState = 0;
    eapolRxLastFlags = eapolRxLastProtos = 0;
    eapolRxLastReplayOk = eapolRxLastReplayCnt = 0;
    rsnSuppRepairs = 0;
    niPmkRepairs = 0;
    eapolInlineRsnRepairs = 0;
    rsnNewPtkRepairs = 0;
    eapolTxMsg2 = eapolTxLastInfo = 0;
    eapolTxFrameLen = 0;
    eapolAnonceCount = 0;
    eapolTxFrameCount = 0;
    bzero(eapolTxFrameLenHist, sizeof(eapolTxFrameLenHist));
    eapolMsg1FrameCount = 0;
    bzero(eapolMsg1FrameLenHist, sizeof(eapolMsg1FrameLenHist));
    rxProtected = rxProtectedDrops = rxQosStripped = rxDecapFixups = 0;
    rxHwdec = rxBsdInput = 0;
    rxNullFrames = 0;
    rxSniffCount = 0;
    bzero(rxSniffLen, sizeof(rxSniffLen));
    secIndCount = secIndPairCcmp = secIndGroupTkip = secIndGroupCcmp = secIndOther = 0;
    secIndLastFlags = secIndLastPeer = 0;
    rxDeferredOk = rxDeferredOverflow = 0;
    dataTxSecured = 0;
    dataTxLastTid = Ath10k::kWmiHttTxLegacyDataTid;
    dataTxLastFlags = Ath10k::kWmiHttTxFlagsDataOpen;
    in80211Input = false;
    // M1d44：默认按参考实现顺序（Authorize → Up），vdev up 后不动 RX 环
    joinAuthorizeBeforeUp = true;
    joinRxCfgOnUp = false;
    joinPeerAssocRefresh = true;
    fwCrashValue = 0;
    fwPendingSamples = 0;
    fwCrashCount = 0;
    rxPumpLastError = nullptr;
    vdevUpAid = 0;
    joinTriggerTick = 0;
    joinStuckResets = 0;
    joinWatchdogResets = 0;
    rxDeferHead = rxDeferTail = rxDeferCount = 0;
    bzero(rxDefer, sizeof(rxDefer));
    bzero(rxDeferScratch, sizeof(rxDeferScratch));
    wmiReclaimTimeouts = 0;
    wmiReclaimPumpFails = 0;
    rxRepostResyncs = rxRepostFailures = 0;
    joinRequestSeq = joinTriggersForSeq = joinAbortResets = 0;
    joinRequestedPrev = false;
    mgmtTxRetries = mgmtTxRetrySuccess = 0;
    dataTxUnconfirmed = 0;
    dataTxAsyncCompletions = 0;
    joinPeerAssocAttempts = joinPeerAssocFails = 0;
    mgmtAssocSeen = 0;
    scanDirected = scanChannelCountUsed = 0;
    mgmtLastIeLen = 0;
    bzero(mgmtLastIeTags, sizeof(mgmtLastIeTags));
    joinLastFailStage = "none";
    joinLastFailReason = "none";
    joinAuthorizeAttempts = joinAuthorizeFails = 0;
    joinVdevUpAttempts = joinVdevUpFails = 0;
    mgmtRxTotal = mgmtRxAuth = mgmtRxAssocResp = mgmtRxDeauth = mgmtRxOther = 0;
    mgmtRxDeauthReason = 0xffffffffu;
    bzero(mgmtRxDeauthSource, sizeof(mgmtRxDeauthSource));
    bzero(mgmtRxDeauthBssid, sizeof(mgmtRxDeauthBssid));
    pmfRequested = false;
    pmfApCaps = 0;
    pmfFixups = 0;
    authPadApplied = 0;
    assocTxCount = assocVariantSent = assocRespCount = assocVariantResp = 0;
    assocLastTxTick = 0;
    assocOriginalLength = 0;
    bzero(assocOriginalBuffer, sizeof(assocOriginalBuffer));
    mgmtRxTracePos = mgmtRxStatusZero = mgmtRxStatusNonZero = 0;
    mgmtRxLastStatus = 0xffffffffu;
    bzero(mgmtRxTrace, sizeof(mgmtRxTrace));
    mgmtRxLastSubtype = 0xff;
    mgmtRxLastState = 0xff;
    assocRespCap = assocRespStatus = assocRespAid = 0;
    joinEnteredRun = 0;
    targetRsnLen = targetRsnGroup = targetRsnPairwise = targetRsnCaps = 0;
    mgmtRxHistPos = 0;
    bzero(mgmtRxHist, sizeof(mgmtRxHist));
    joinFeedOk = joinFeedSkipped = 0;
    httTxId = 0;
    httTxIdCurrent = 0;
    httTxOwned = httTxComplete = false;
    httTxStatus = 0;
    httSeq = 0;
    rxPumpRunning = false;
    rxPumpRestartPending = false;
    feedingFrames = false;
    joinTriggerPending = false;
    joinTriggered = false;
    joinNextAllowedTick = 0;
    joinTriggerChecks = 0;
    newstateCalls = 0;
    newstateScanCalls = 0;
    newstateSoftcMiss = 0;
    newstateLastState = 0xffffffffu;
    scanTimerFires = 0;
    joinTargetMisses = 0;
    joinTargetFrames = joinTargetFramesAuth = joinTargetBeaconsAuth = 0;
    joinTargetAuthResp = 0;
    joinTargetChan = joinTargetLastChannel = joinTargetLastSnr = 0;
    joinTargetLastSubtype = 0xff;
    joinTriggerCount = 0;
    macReconfigAcks = 0;
    macReconfigNextTick = 0;
    rxCall = thread_call_allocate_with_options(
        rxPumpEntry, this, THREAD_CALL_PRIORITY_USER, THREAD_CALL_OPTIONS_ONCE);
    if (!rxCall)
        IOLog("Ath10kHal: RX pump thread_call allocation failed\n");
    rxPumpEvents = rxPumpErrors = 0;

    bringUpCall = nullptr;
    bringUpRunning = false;
    shuttingDown = false;

    // AirportItlwm::start() 在 attach() 之前就写好了这两个字段，
    // 而下面要整体 bzero(ic)——必须先备份再恢复，否则：
    //   ic_event_handler 被清空 → WCL 永远收不到 BEACON/SCAN_DONE →
    //   系统 Wi-Fi 列表永远为空（M1-c3 r3 真机就是这样：驱动侧 174 帧、
    //   15 个节点全对，但 airport -s 什么都没有、scan-done-events = 0）。
    void (*presetEventHandler)(struct ieee80211com *, int, void *) = ic.ic_event_handler;
    const UInt32 presetUserFlags = ic.ic_userflags;

    bzero(&ic, sizeof(ic));
    ic.ic_event_handler = presetEventHandler;
    ic.ic_userflags = presetUserFlags;

    // M0 占位 MAC（M0.1c 固件启动后改为 OTP 回读值）
    placeholderMac[0] = 0x02;
    placeholderMac[1] = 0x11;
    placeholderMac[2] = 0x22;
    placeholderMac[3] = 0x33;
    placeholderMac[4] = 0x44;
    placeholderMac[5] = 0x55;
    IEEE80211_ADDR_COPY(ic.ic_myaddr, placeholderMac);

    // bzero 后 ic_opmode == 0，在 IEEE80211_STA_ONLY 构建里那是个非法值
    // （IBSS 枚举被编译掉了），必须显式声明为基础设施站点模式。
    ic.ic_opmode = IEEE80211_M_STA;
    ic.ic_caps = IEEE80211_C_WEP | IEEE80211_C_RSN |
                 IEEE80211_C_SCANALL | IEEE80211_C_SCANALLBAND |
                 IEEE80211_C_SHSLOT | IEEE80211_C_SHPREAMBLE |
                 IEEE80211_C_QOS | IEEE80211_C_TX_AMPDU;
    // M1d64：完整照抄 itlwm iwm 的 HT 能力初始化（mac80211.cpp:4906-4910 与
    // iwm_setup_ht_rates():295-309）。
    //
    // 之前这里只设了 SGI20 与 SMPS，**没有**设置 ic_sup_mcs / ic_tx_mcs_set /
    // ic_ampdu_params。后果是关联请求里的 HT Capabilities IE 变成：
    //   2d 1a 2c00 00 0000000000000000000000000000
    //          ↑     ↑  ← RX MCS 掩码全 0 = 声称不支持任何 MCS
    // 一个声明支持 HT、却报"零 MCS"的关联请求，HT AP 会直接丢弃（同
    // Privacy 位缺失一样属于静默丢弃，不回状态码）。
    ic.ic_htcaps = IEEE80211_HTCAP_SGI20 |
                   (IEEE80211_HTCAP_SMPS_DIS << IEEE80211_HTCAP_SMPS_SHIFT) |
                   IEEE80211_HTCAP_CBW20_40 | IEEE80211_HTCAP_SGI40;
    ic.ic_htxcaps = 0;
    ic.ic_txbfcaps = 0;
    ic.ic_aselcaps = 0;
    // A-MPDU：空间流 4 档 + 64 KiB（与 iwm 完全一致）
    ic.ic_ampdu_params = (IEEE80211_AMPDU_PARAM_SS_4 | 0x3);
    // 1x1 设备：MCS 0-7；TX 与 RX 相同
    ic.ic_tx_mcs_set = IEEE80211_TX_MCS_SET_DEFINED;
    for (UInt32 i = 0; i < sizeof(ic.ic_sup_mcs); ++i)
        ic.ic_sup_mcs[i] = 0;
    ic.ic_sup_mcs[0] = 0xff;          // MCS 0-7（1 条空间流）
    ic.ic_max_rxrate = 72;            // 20MHz / 1SS / MCS7 短 GI（仅作 IE 提示）
    ic.ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
    ic.ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
    ic.ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;
    ic.ic_max_rssi   = 90;
    ic.ic_ibss_chan  = &ic.ic_channels[1];
    ic.ic_curmode    = IEEE80211_MODE_AUTO;

    initChannelMap();

    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    ifp->if_softc    = this;
    ifp->if_flags    = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
    ifp->if_ioctl    = ieee80211_ioctl;
    ifp->if_start    = ath_start;
    ifp->if_watchdog = ath_watchdog;
    memcpy(ifp->if_xname, "ath0", sizeof("ath0"));

    if_attach(ifp);
    ieee80211_ifattach(ifp, getController());
    ieee80211_media_init(ifp);

    // ieee80211_proto_attach（在 ifattach 里）会把 ic_newstate 换成 net80211
    // 自己的状态机，所以 ath_newstate 必须在这之后重新装上，否则永远不会
    // 被调用（M1-c3 排查时发现的老问题）。
    defaultNewState  = ic.ic_newstate;
    ic.ic_newstate   = ath_newstate;
    // M1d115：crypto_attach() 也会把 ic_set_key 覆盖成软件实现；
    // 必须在 ifattach 之后重新绑定，否则 msg3 只装软件 key，固件 SET_KEY 不执行。
    ic.ic_set_key    = ath_set_key;
    ic.ic_delete_key = ath_delete_key;

    attached = true;

    // 熔断开关：boot-arg "ath10k_scan=0" 可整体关闭 M1-c3 扫描，
    // 用于在不重新编译的情况下排除扫描/喂帧路径（见 docs/13）。
    {
        int scanArg = 1;
        if (PE_parse_boot_argn("ath10k_scan", &scanArg, sizeof(scanArg)))
            scanDisabled = (scanArg == 0);
        if (scanDisabled)
            IOLog("Ath10kHal: M1-c3 scanning disabled by boot-arg ath10k_scan=0\n");
    }

    // 1 Hz 扫描轮询（按请求 + 退避，见 runScanWork 注释）
    startScanTimer();

    // M1-d：连接用的 DMA 缓冲 + 开关（boot-arg ath10k_join=0 可整体关闭）
    {
        int joinArg = 1;
        if (PE_parse_boot_argn("ath10k_join", &joinArg, sizeof(joinArg)))
            joinEnabled = (joinArg != 0);
        if (!joinEnabled)
            IOLog("Ath10kHal: M1-d join disabled by boot-arg ath10k_join=0\n");

        // M1d44：命令顺序与 RX 环重投的对照开关（不改代码即可做 A/B）
        int arg = 1;
        if (PE_parse_boot_argn("ath10k_auth_before_up", &arg, sizeof(arg)))
            joinAuthorizeBeforeUp = (arg != 0);
        // RX_RING_CFG repost after VDEV_UP is known to trigger a firmware
        // assertion on the observed M1d43 path. Keep the experimental boot arg
        // ignored until a documented firmware-safe quiesce/reset sequence exists.
        arg = 0;
        if (PE_parse_boot_argn("ath10k_rxcfg_on_up", &arg, sizeof(arg)) && arg != 0)
            IOLog("Ath10kHal: ignoring unsafe ath10k_rxcfg_on_up=1; RX ring stays configured\n");
        joinRxCfgOnUp = false;
        arg = 1;
        if (PE_parse_boot_argn("ath10k_peerassoc_refresh", &arg, sizeof(arg)))
            joinPeerAssocRefresh = (arg != 0);
        arg = 0;
        if (PE_parse_boot_argn("ath10k_peerassoc_prepare", &arg, sizeof(arg)))
            joinPeerAssocPrepare = (arg != 0);
        arg = 0;
        if (PE_parse_boot_argn("ath10k_assoc_variants", &arg, sizeof(arg)))
            joinAssocVariants = (arg != 0);
        arg = 1;
        if (PE_parse_boot_argn("ath10k_peerassoc_authorize", &arg, sizeof(arg)))
            joinPeerAssocAuthorize = (arg != 0);
        arg = 30;
        if (PE_parse_boot_argn("ath10k_txpower", &arg, sizeof(arg)))
            joinTxPowerHalfDbm = (arg > 0 && arg <= 80) ? (UInt32)arg : 30;
        // RX recycling is deliberately hard-disabled. The current DMA
        // index sync API reports only success/failure and cannot prove that a
        // failed producer-index sync was not observed by firmware. Accepting
        // ath10k_rx_recycle=1 here could therefore repost a buffer twice.
        // Keep the boot argument ignored until a proven quiesce/rollback
        // protocol and bounded production refill transaction are integrated.
        arg = 0;
        if (PE_parse_boot_argn("ath10k_rx_recycle", &arg, sizeof(arg)) && arg != 0)
            IOLog("Ath10kHal: ath10k_rx_recycle ignored; RX recycle is not safe yet\n");
        rxRecycleEnabled = false;
        arg = 0;
        if (PE_parse_boot_argn("ath10k_conn_barrier", &arg, sizeof(arg)))
            joinConnectionBarrier = (arg != 0);
        arg = 1;
        if (PE_parse_boot_argn("ath10k_assoc_retry", &arg, sizeof(arg)))
            assocRetryEnabled = (arg != 0);
        arg = 1;
        if (PE_parse_boot_argn("ath10k_force_psk", &arg, sizeof(arg)))
            forceAutoJoinPsk = (arg != 0);
        // M1d87：可选的真实口令（仅供自测连接使用，不落盘、不发布）
        autoJoinPskLen = 0;
        autoJoinPskDerived = 0;
        bzero(autoJoinPsk, sizeof(autoJoinPsk));
        {
            char pskArg[64] = {};
            if (PE_parse_boot_argn("ath10k_autojoin_psk", pskArg, sizeof(pskArg))) {
                UInt32 n = 0;
                while (pskArg[n] && n + 1 < sizeof(autoJoinPsk)) {
                    autoJoinPsk[n] = pskArg[n];
                    ++n;
                }
                autoJoinPsk[n] = 0;
                autoJoinPskLen = n;
                IOLog("Ath10kHal: 自测连接使用 boot-arg 口令（长度 %u）\n", n);
            }
        }
        IOLog("Ath10kHal: join order auth-before-up=%d rxcfg-on-up=%d peerassoc-refresh=%d\n",
              (int)joinAuthorizeBeforeUp, (int)joinRxCfgOnUp, (int)joinPeerAssocRefresh);
        if (joinEnabled) {
            const bool ok =
                txFrameBuffer.allocate(kMgmtTxBufferBytes, 128, nullptr,
                                       Ath10kDMABuffer::Role::Payload) &&
                txFragBuffer.allocate(kMgmtTxFragmentBytes, 16, nullptr) &&
                txPacketBuffer.allocate(kMgmtTxCommandBytes, Ath10k::kCEDescriptorRingAlign, nullptr);
            if (!ok) {
                joinEnabled = false;
                joinStatus = "join-buffer-alloc-failed";
                IOLog("Ath10kHal: M1-d TX buffers alloc FAILED, join disabled\n");
            } else {
                IOLog("Ath10kHal: M1-d TX buffers ready (frame=%u frag=%u cmd=%u)\n",
                      kMgmtTxBufferBytes, kMgmtTxFragmentBytes, kMgmtTxCommandBytes);
            }
        }
    }

    // ===== 异步 bring-up =====
    // 固件阶段（OTP + 727 KB 固件 + 回读校验）耗时 10 s 量级，
    // 不能阻塞 attach() —— 那会直接拖住 IOConfigThread 导致开机卡顿。
    bringUpCall = thread_call_allocate_with_priority(bringUpCallEntry, this,
                                                     THREAD_CALL_PRIORITY_USER);
    if (bringUpCall) {
        thread_call_enter(bringUpCall);
        IOLog("Ath10kHal: attach done; bring-up queued asynchronously\n");
    } else {
        IOLog("Ath10kHal: thread_call unavailable; bring-up runs synchronously\n");
        probeHardware();
        publishHardwareProperties();
    }
    return true;
}

void Ath10kHal::
detach(IOPCIDevice *device)
{
    // Publish shutdown under the same lock used by scheduleJoinWork(), so
    // no producer can pass the shutdown check while detach is stopping calls.
    if (stateQueueLock) {
        IOSimpleLockLock(stateQueueLock);
        shuttingDown = true;
        IOSimpleLockUnlock(stateQueueLock);
    } else {
        shuttingDown = true;
    }
    if (bringUpCall) {
        // M1d119：cancel 不等于线程已退出；bring-up 也会调用 wmiPumpOnce/
        // armWmiRx 并访问 DMA 缓冲，必须等它真正结束后才能 releaseAll()。
        thread_call_cancel_wait(bringUpCall);
        thread_call_free(bringUpCall);
        bringUpCall = nullptr;
    }
    for (UInt32 i = 0; i < 500 && bringUpRunning; ++i)
        IOSleep(10);
    if (bringUpRunning) {
        IOLog("Ath10kHal: detach aborted bring-up still running; DMA not released\n");
        return;
    }
    stopScanTimer();

    // RX pump owns WMI/CE2 DMA state. Remove its call handle under the
    // scheduling lock, then cancel/wait outside the lock before releasing DMA.
    cancelRxPump();
    for (UInt32 i = 0; i < 500 && rxPumpIsRunning(); ++i)
        IOSleep(10);
    if (rxPumpIsRunning()) {
        // Fail closed：宁可泄漏本次 detach 的资源，也不能释放泵正在使用的 DMA。
        IOLog("Ath10kHal: detach aborted RX-pump still running; DMA not released\n");
        return;
    }

    if (scanCall) {
        // 先取消再等待：worker 每轮都会检查 shuttingDown，这里保证它真的退出后
        // 才继续 ifdetach / releaseAll（否则会释放它正在读的 DMA 缓冲）。
        thread_call_cancel_wait(scanCall);
        thread_call_free(scanCall);
        scanCall = nullptr;
    }
    for (UInt32 i = 0; i < 500 && scanWorkRunning; ++i)
        IOSleep(10);
    if (scanWorkRunning) {
        // Fail closed：扫描 worker 仍可能访问 WMI/CE/DMA 与 net80211 状态；
        // 不允许继续 ifdetach 或 releaseAll()，避免释放其正在使用的资源。
        IOLog("Ath10kHal: detach aborted scan-worker still running; DMA not released\n");
        return;
    }

    // net80211 ifdetach() 可能释放/改写 ic 状态；先停止仍可能读取 ic、
    // WMI 或 CE/DMA 的 TX 与连接 worker，再进入协议栈拆除。
    cancelTxService();
    cancelJoinWork();

    // 拆除前恢复 host PCIe ASPM 设置；target 若持有 DMA ring，随后保持在全局复位中。
    restoreASPM();
    if (!quiesceTargetForTeardown()) {
        // 设备级 DMA 停止无法确认时，绝不执行 ifdetach/releaseAll 或 BAR unmap。
        IOLog("Ath10kHal: detach aborted; target DMA quiesce unconfirmed, resources retained\n");
        return;
    }
    // 无 DMA ownership 时仍按常规释放 SOC_WAKE；成功复位时 helper 已清除此标志，
    // 避免对处于 reset 的 target 再发 MMIO。
    releaseTargetWake();

    if (attached) {
        ieee80211_ifdetach(&ic.ic_ac.ac_if);
        attached = false;
    }
    releaseAll();
}

IOReturn Ath10kHal::
enable(IONetworkInterface *netif)
{
    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    // IFF_RUNNING 必须一起置位：WCL 的扫描请求入口
    // （AirportItlwmSkywalkInterface::beginWCLScan）第一道门就检查它，
    // 只置 IFF_UP 会让所有扫描请求直接返回 kIOReturnNotReady。
    // M1d128：Wi-Fi 关开时 WCL 可能先把 IFF_UP 置上，原来的
    // `if (IFF_UP) return` 会跳过 RUNNING，导致列表永久为空。
    if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING))
        return kIOReturnSuccess;
    if (ifp->if_flags & IFF_UP)
        ++ifRunningRepairs;
    ifp->if_flags |= (IFF_UP | IFF_RUNNING);
    IOLog("Ath10kHal: enable() -> IFF_UP|IFF_RUNNING (repairs=%u)\n",
          ifRunningRepairs);
    return kIOReturnSuccess;
}

IOReturn Ath10kHal::
disable(IONetworkInterface *netif)
{
    struct _ifnet *ifp = &ic.ic_ac.ac_if;
    ifp->if_flags &= ~(IFF_UP | IFF_RUNNING);
    // 注意：这里**故意不发** IEEE80211_EVT_DRIVER_STOPPED。
    // disable() 在系统关机时也会被 setPOWER 调用，而 WCL 收到该事件会走
    // finishWCLScan/finishWCLJoin 并向用户态 postMessage；在关机竞态里投递
    // 可能阻塞，进而让关机不干净（真机 2026-11-18 00:43 那次开机卡在
    // AppleNvme Assert 就怀疑是这条链）。停机通知只在 detach() 里发。
    return kIOReturnSuccess;
}

struct ieee80211com *Ath10kHal::
get80211Controller()
{
    return &ic;
}

ItlDriverInfo *Ath10kHal::
getDriverInfo()
{
    return this;
}

ItlDriverController *Ath10kHal::
getDriverController()
{
    return this;
}

void Ath10kHal::
free()
{
    IOLog("%s\n", __FUNCTION__);
    super::free();
}

void Ath10kHal::
releaseAll()
{
    cancelTxService();
    // 必须等 worker 真正退出再释放锁/缓冲，否则它会踩到已释放的内存
    cancelJoinWork();
    if (joinLock) {
        IOLockFree(joinLock);
        joinLock = nullptr;
    }
    if (txQueueLock) {
        // txCall 已在上面 cancel_wait，不会再有持锁者
        IOLockFree(txQueueLock);
        txQueueLock = nullptr;
    }
    if (stateQueueLock) {
        IOSimpleLockFree(stateQueueLock);
        stateQueueLock = nullptr;
    }
    if (wmiPumpStateLock) {
        IOSimpleLockFree(wmiPumpStateLock);
        wmiPumpStateLock = nullptr;
    }
    if (httRxIds) {
        IODelete(httRxIds, UInt16, Ath10k::kHTTRingEntries);
        httRxIds = nullptr;
    }
    // releaseAll() is reached only after detach has stopped host workers and
    // quiesced a target that may own DMA. Release every TX allocation here as
    // well; the per-slot data buffers are lazy allocations and otherwise leak
    // across detach/reattach cycles.
    txFrameBuffer.release();
    txFragBuffer.release();
    txPacketBuffer.release();
    for (UInt32 i = 0; i < kDataTxSlots; ++i) {
        dataTxBuffers[i].payload.release();
        dataTxBuffers[i].fragments.release();
        dataTxBuffers[i].command.release();
        dataTxSlots[i] = DataTxSlot{};
    }
    dataTxPending = 0;
    httRxPool.release();
    httRxRing.release();
    httRxIndex.release();
    httTxBuffer.release();
    for (UInt32 i = 0; i < Ath10k::kWMIHostMemoryMax; ++i)
        wmiHostMemory[i].release();
    wmiTxBuffer.release();
    wmiRxBuffer.release();
    htcControlBuffer.release();
    htcCtrlRxBuffer.release();
    htcReadyBuffer.release();
    bmiRequestBuffer.release();
    bmiResponseBuffer.release();
    ceDiagBounce.release();
    releaseCERings();
    regs.detach();
    if (bar0Map) {
        bar0Map->release();
        bar0Map = nullptr;
    }
    pciNub = nullptr;
}

// ---------------------------------------------------------------------------
// ItlDriverInfo 接口
// ---------------------------------------------------------------------------
const char *Ath10kHal::
getFirmwareVersion()
{
    return "hw-probe";
}

int16_t Ath10kHal::
getBSSNoise()
{
    return -96;
}

bool Ath10kHal::
is5GBandSupport()
{
    return true;
}

int Ath10kHal::
getTxNSS()
{
    return 1;
}

const char *Ath10kHal::
getFirmwareName()
{
    if (hwCandidate && hwCandidate->chipName)
        return hwCandidate->chipName;
    return "Qualcomm Atheros QCA9377";
}

UInt32 Ath10kHal::
supportedFeatures()
{
    return kIONetworkFeatureMultiPages;
}

const char *Ath10kHal::
getFirmwareCountryCode()
{
    return "US";
}

uint32_t Ath10kHal::
getTxQueueSize()
{
    return 256;
}

// ---------------------------------------------------------------------------
// ItlDriverController 接口
// ---------------------------------------------------------------------------
void Ath10kHal::
clearScanningFlags()
{
}

IOReturn Ath10kHal::
setMulticastList(IOEthernetAddress *addr, int count)
{
    return kIOReturnSuccess;
}
