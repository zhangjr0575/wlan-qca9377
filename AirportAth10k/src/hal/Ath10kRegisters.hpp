// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// QCA6174/QCA9377 PCIe 寄存器布局与 CE 配置。
// 数值来自 Linux ath10k qca6174_regs/qca6174_values 与 Ath10kMac 的实测实现。

#pragma once

#include <stdint.h>
#include <stddef.h>

namespace Ath10kCore {
namespace Reg {

// ---- RTC / SOC ------------------------------------------------------------
static constexpr uint32_t kRtcSocBase        = 0x00000800;
static constexpr uint32_t kSocCoreBase       = 0x0003a000;
static constexpr uint32_t kSocChipIdOffset   = 0x000000f0;
static constexpr uint32_t kFwIndicator       = 0x0003a028;

static constexpr uint32_t kChipIdRevisionMask = 0x00000f00;
static constexpr uint32_t kChipIdRevisionShift = 8;

static constexpr uint32_t kRtcStateOffset    = 0x00000000;
static constexpr uint32_t kRtcStateMask      = 0x00000007;
static constexpr uint32_t kRtcStateValueOn   = 3;

static constexpr uint32_t kSocWakeOffset     = 0x00000004;
static constexpr uint32_t kSocWakeMask       = 0x00000001;
static constexpr uint32_t kSocWakeReset      = 0x00000000;

static constexpr uint32_t kGlobalResetOffset = 0x00000008;
static constexpr uint32_t kGlobalResetMask   = 0x00000001;

static constexpr uint32_t kSocResetControlOffset      = 0x00000000;
static constexpr uint32_t kSocResetControlSI0Mask      = 0x00000000;
static constexpr uint32_t kSocResetControlCeMask       = 0x00000001;
static constexpr uint32_t kSocResetControlCpuWarmMask  = 0x00000040;

static constexpr uint32_t kSocLFTimerControl0Offset = 0x00000050;
static constexpr uint32_t kSocLFTimerEnableMask     = 0x00000004;

static constexpr uint32_t kCoreCtrlOffset        = 0x00000000;
static constexpr uint32_t kCoreCtrlPcieReg31Mask = 0x00000800;
static constexpr uint32_t kCoreCtrlCpuIntrMask   = 0x00002000;

static constexpr uint32_t kPcieIntrEnableOffset  = 0x00000008;
static constexpr uint32_t kPcieIntrCauseOffset   = 0x0000000c;
static constexpr uint32_t kPcieIntrClearOffset   = 0x00000014;
static constexpr uint32_t kPcieIntrFirmwareMask  = 0x00000400;
static constexpr uint32_t kPcieIntrCeMaskAll     = 0x0007f800;

static constexpr uint32_t kFwIndicatorEventPending = 0x00000001;
static constexpr uint32_t kFwIndicatorInitialized  = 0x00000002;

static constexpr uint32_t kPcieLocalBase = 0x00080000;

// PCIe local (relative to kPcieLocalBase)
static constexpr uint32_t kRtcStateFromLocal   = 0x00000000;
static constexpr uint32_t kSocWakeFromLocal    = 0x00000004;
static constexpr uint32_t kGlobalResetFromLocal = 0x00000008;
static constexpr uint32_t kPcieStatePipeCfg    = 0x00000000;
static constexpr uint32_t kPcieStateServiceMap = 0x00000004;
static constexpr uint32_t kPcieStateConfigFlags = 0x00000020;
static constexpr uint32_t kPcieConfigFlagEnableL1 = 0x00000001;

// 超时/延迟（微秒，除非特别标注）
static constexpr uint32_t kWakeTimeoutUs   = 30000;
static constexpr uint32_t kWakeLateUs      = 10000;
static constexpr uint32_t kTargetInitTimeoutMs = 3000;
static constexpr uint32_t kTargetInitPollMs    = 10;
static constexpr uint32_t kColdResetDelayMs    = 20;
static constexpr uint32_t kWarmResetDelayMs    = 10;

inline uint32_t chipIdOffset(uint32_t base = kRtcSocBase) {
    return base + kSocChipIdOffset;
}
inline uint8_t chipRevision(uint32_t chipId) {
    return static_cast<uint8_t>((chipId & kChipIdRevisionMask) >> kChipIdRevisionShift);
}
inline uint32_t rtcStateValue(uint32_t value) { return value & kRtcStateMask; }
inline uint32_t rtcStateOffset() { return kPcieLocalBase + kRtcStateFromLocal; }
inline uint32_t socWakeOffset() { return kPcieLocalBase + kSocWakeFromLocal; }
inline uint32_t globalResetOffset() { return kPcieLocalBase + kGlobalResetFromLocal; }

// ---- Copy Engine ----------------------------------------------------------
static constexpr uint32_t kCeCount        = 8;
static constexpr uint32_t kCeBaseStride   = 0x00000400;
static constexpr uint32_t kCe0Base        = 0x00034400;
static constexpr uint32_t kCeWrapperBase  = 0x00034000;
static constexpr uint32_t kCeDescriptorSize = 8;
static constexpr uint32_t kCeRingAlign      = 8;
static constexpr uint32_t kHttH2TSrcEntries = 8192;
static constexpr uint32_t kCeDiagTransferLimit = 2048;

inline uint32_t ceBase(uint32_t ce) {
    return kCe0Base + ce * kCeBaseStride;
}

// CE 寄存器（相对 CE base）
static constexpr uint32_t kCeSrcRingBaseLo   = 0x00000000;
static constexpr uint32_t kCeSrcRingSize     = 0x00000004;
static constexpr uint32_t kCeDstRingBaseLo   = 0x00000008;
static constexpr uint32_t kCeDstRingSize     = 0x0000000c;
static constexpr uint32_t kCeCtrl1           = 0x00000010;
static constexpr uint32_t kCeCommand         = 0x00000018;
static constexpr uint32_t kCeHostIE          = 0x0000002c;
static constexpr uint32_t kCeHostIS          = 0x00000030;
static constexpr uint32_t kCeMiscIE          = 0x00000034;
static constexpr uint32_t kCeMiscIS          = 0x00000038;
static constexpr uint32_t kCeSrcWriteIndex   = 0x0000003c;
static constexpr uint32_t kCeDstWriteIndex   = 0x00000040;
static constexpr uint32_t kCeCurrentSrcRead  = 0x00000044;
static constexpr uint32_t kCeCurrentDstRead  = 0x00000048;
static constexpr uint32_t kCeSrcWatermark    = 0x0000004c;
static constexpr uint32_t kCeDstWatermark    = 0x00000050;

static constexpr uint32_t kCeCtrl1DmaxMask        = 0x0000ffff;
static constexpr uint32_t kCeCtrl1SrcByteSwapMask = 0x00010000;
static constexpr uint32_t kCeCtrl1DstByteSwapMask = 0x00020000;

static constexpr uint32_t kCeHostInterruptMask    = 0x0000001f;
static constexpr uint32_t kCeMiscErrorMask        = 0x000007e0;
static constexpr uint32_t kCeHostCopyCompleteMask = 0x00000001;
static constexpr uint32_t kCeHostWatermarkMask    = 0x0000001e;

static constexpr uint32_t kCeWatermarkHighMask = 0x0000ffff;
static constexpr uint32_t kCeWatermarkLowMask  = 0xffff0000;

// qcax CE descriptor: 32-bit address, 16-bit nbytes, 16-bit flags.
struct CeDescriptor {
    uint32_t address;
    uint16_t nbytes;
    uint16_t flags;
};
static_assert(sizeof(CeDescriptor) == kCeDescriptorSize, "CE descriptor ABI");

// ath10k_ce_send(transfer_id = -1, flags = 0) 在 QCA6174 上的 metadata。
static constexpr uint16_t kCeDescriptorFlagsAnonymous = 0xfffc;

inline uint32_t ceRingNext(uint32_t index, uint32_t entries) {
    return (index + 1u) & (entries - 1u);
}
inline uint32_t watermarkValue(uint32_t low, uint32_t high) {
    return ((low & 0xffffu) << 16) | (high & 0xffffu);
}

struct CeHostConfig {
    uint32_t srcEntries;
    uint32_t srcSizeMax;
    uint32_t dstEntries;
    bool     disableInterrupt;
    bool     poll;
    const char *role;
};

// Linux pci_host_ce_config_wlan[]，QCA6174/QCA9377 将 CE5 置为 unused。
static constexpr CeHostConfig kCeHostConfig[kCeCount] = {
    {16,                      256,  0,    false, false, "HTC control H2T"},
    {0,                       2048, 512,  false, false, "HTT+HTC T2H"},
    {0,                       2048, 128,  false, false, "WMI T2H"},
    {32,                      2048, 0,    false, false, "WMI H2T"},
    {kHttH2TSrcEntries,       256,  0,    true,  false, "HTT H2T"},
    {0,                       0,    0,    false, false, "unused on QCA6174/QCA9377"},
    {0,                       0,    0,    false, false, "target autonomous"},
    {2,                       kCeDiagTransferLimit, 2, false, true, "diagnostic window"},
};

struct CeSnapshot {
    uint32_t id = 0;
    uint32_t base = 0;
    uint32_t srcBase = 0xffffffffu;
    uint32_t srcSize = 0xffffffffu;
    uint32_t dstBase = 0xffffffffu;
    uint32_t dstSize = 0xffffffffu;
    uint32_t ctrl1 = 0xffffffffu;
    uint32_t command = 0xffffffffu;
    uint32_t hostIE = 0xffffffffu;
    uint32_t miscIE = 0xffffffffu;
    uint32_t srcWriteIndex = 0xffffffffu;
    uint32_t dstWriteIndex = 0xffffffffu;
    uint32_t currentSrcRead = 0xffffffffu;
    uint32_t currentDstRead = 0xffffffffu;
    uint32_t srcWatermark = 0xffffffffu;
    uint32_t dstWatermark = 0xffffffffu;
    bool valid = false;
};

} // namespace Reg
} // namespace Ath10kCore