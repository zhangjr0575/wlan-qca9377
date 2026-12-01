// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// QCA6174/QCA9377 target CE pipe table and service map used by init_config.
// Values mirror ath10k ce_pipe_config / ce_service_to_pipe for QCA9377 hw1.1.

#pragma once

#include <stdint.h>

namespace Ath10kCore {
namespace Diag {

constexpr uint32_t kPipeDirNone  = 0;
constexpr uint32_t kPipeDirIn    = 1;
constexpr uint32_t kPipeDirOut   = 2;
constexpr uint32_t kPipeDirInOut = 3;

struct TargetCePipeConfig {
    uint32_t pipeNum;
    uint32_t pipeDir;
    uint32_t nEntries;
    uint32_t nBytesMax;
    uint32_t flags;
    uint32_t reserved;
};

struct TargetServiceToPipe {
    uint32_t serviceId;
    uint32_t pipeDir;
    uint32_t pipeNum;
};

constexpr uint32_t kSvcRsvdCtrl   = 0x0001;
constexpr uint32_t kSvcWmiControl = 0x0100;
constexpr uint32_t kSvcWmiDataBE  = 0x0101;
constexpr uint32_t kSvcWmiDataBK  = 0x0102;
constexpr uint32_t kSvcWmiDataVI  = 0x0103;
constexpr uint32_t kSvcWmiDataVO  = 0x0104;
constexpr uint32_t kSvcHttData    = 0x0300;
constexpr uint32_t kSvcTestRaw    = 0xfe00;

constexpr uint32_t kCeConfigCount = 7;
constexpr TargetCePipeConfig kCeConfig[kCeConfigCount] = {
    {0, kPipeDirOut,   32,  256, 0, 0},
    {1, kPipeDirIn,    32, 2048, 0, 0},
    {2, kPipeDirIn,    64, 2048, 0, 0},
    {3, kPipeDirOut,   32, 2048, 0, 0},
    {4, kPipeDirOut,  256,  256, 0, 0},
    {5, kPipeDirOut,   32, 2048, 0, 0},
    {6, kPipeDirInOut, 32, 4096, 0, 0},
};
constexpr uint32_t kCeConfigBytes = sizeof(kCeConfig);

constexpr uint32_t kServiceMapCount = 17;
constexpr TargetServiceToPipe kServiceMap[kServiceMapCount] = {
    {kSvcWmiDataVO,  kPipeDirOut, 3},
    {kSvcWmiDataVO,  kPipeDirIn,  2},
    {kSvcWmiDataBK,  kPipeDirOut, 3},
    {kSvcWmiDataBK,  kPipeDirIn,  2},
    {kSvcWmiDataBE,  kPipeDirOut, 3},
    {kSvcWmiDataBE,  kPipeDirIn,  2},
    {kSvcWmiDataVI,  kPipeDirOut, 3},
    {kSvcWmiDataVI,  kPipeDirIn,  2},
    {kSvcWmiControl, kPipeDirOut, 3},
    {kSvcWmiControl, kPipeDirIn,  2},
    {kSvcRsvdCtrl,   kPipeDirOut, 0},
    {kSvcRsvdCtrl,   kPipeDirIn,  1},
    {kSvcTestRaw,    kPipeDirOut, 0},
    {kSvcTestRaw,    kPipeDirIn,  1},
    {kSvcHttData,    kPipeDirOut, 4},
    {kSvcHttData,    kPipeDirIn,  1},
    {0,              kPipeDirNone, 0},
};
constexpr uint32_t kServiceMapBytes = sizeof(kServiceMap);

// Target host-interest fields used by init_config.
constexpr uint32_t kHostInterestBase         = 0x00400800;
constexpr uint32_t kHiInterconnectOffset     = 0x000000f8;
constexpr uint32_t kHiEarlyAllocOffset       = 0x00000100;
constexpr uint32_t kHiOptionFlag2Offset      = 0x000000cc;
constexpr uint32_t kHiInterconnectAddress    = kHostInterestBase + kHiInterconnectOffset;
constexpr uint32_t kHiEarlyAllocAddress      = kHostInterestBase + kHiEarlyAllocOffset;
constexpr uint32_t kHiOptionFlag2Address     = kHostInterestBase + kHiOptionFlag2Offset;

constexpr uint32_t kPcieStatePipeCfgOffset     = 0x00000000;
constexpr uint32_t kPcieStateServiceMapOffset  = 0x00000004;
constexpr uint32_t kPcieStateConfigFlagsOffset = 0x00000020;
constexpr uint32_t kPcieConfigFlagEnableL1     = 0x00000001;

constexpr uint32_t kHiEarlyAllocMagic      = 0x00006d8a;
constexpr uint32_t kHiEarlyAllocMagicShift = 16;
constexpr uint32_t kHiOptionEarlyCfgDone   = 0x00000010;

constexpr uint32_t kCe7TransferLimit = 2048;

} // namespace Diag
} // namespace Ath10kCore