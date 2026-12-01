// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// M1 前置诊断：PCIe 映射 + 目标唤醒/冷复位/target init + chip ID 复核。
// 不做 DMA、不下载固件、不创建网络接口。仅用于 USB EFI bring-up。
// 加载后会复位 Wi-Fi 设备；不要与 Ath10kMac/AirportAth10k 同时加载。

#pragma once

#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "Ath10kDma.hpp"
#include "Ath10kBmiCodec.hpp"
#include "Ath10kScanCache.hpp"
#include "Ath10kConnectRequest.hpp"
#include "Ath10kHttT2h.hpp"
#include "Ath10kM3Connection.hpp"
#include "Ath10kKernelCrypto.hpp"
#include "../m3/port/shared/Ath10kSupplicant.hpp"

class Ath10kPciDevice : public IOService {
    OSDeclareDefaultStructors(Ath10kPciDevice)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
    IOReturn runLiveCommand(uint32_t command, uint64_t &result);
    IOReturn runLiveConnect(const Ath10kConnectRequest &request, uint64_t &result);

    // 供 BmiBoot/PciBmiTransport 使用；调用前必须完成 prepareBmiPipes。
    bool bmiExchange(const uint8_t *request, uint32_t requestLength,
                     uint8_t *response, uint32_t &responseLength);
    bool bmiSendOnly(const uint8_t *request, uint32_t requestLength);

private:
    bool mapBar0();
    void unmapBar0();
    bool read32(UInt32 offset, UInt32 &value) const;
    bool write32(UInt32 offset, UInt32 value) const;

    bool disableAspm();
    bool forceD0();
    bool waitForPcieLink(uint32_t timeoutMs);
    bool wakeTarget();
    void releaseWake();
    bool coldResetTarget();
    bool waitForTargetInit();
    bool readChipId(UInt32 &chipId, UInt8 &revision);
    void cleanupStart(IOService *provider);

    // M1 BMI 诊断（默认不执行；用 -DATH10K_BOOTPROBE_BMI=1 构建后启用）。
    bool prepareBmiPipes();
    bool prepareCe7Pipes();
    bool targetCpuToCeAddress(uint32_t targetAddress, uint32_t &ceAddress);
    bool ce7Read(uint32_t targetAddress, void *out, uint32_t nbytes);
    bool ce7Write(uint32_t targetAddress, const void *data, uint32_t nbytes);
    bool ce7Transfer(bool write, uint32_t targetAddress, void *data, uint32_t nbytes);
    bool runInitConfig();
    bool wakeTargetCpuForBmi();
    bool bmiGetTargetInfo();
    bool bmiReadMemory(uint32_t address, uint8_t *out, uint32_t length);
    bool bmiUploadBoard();
    bool bmiUploadOtp();
    bool bmiUploadFirmware();
    bool bmiDone();
    bool htcArmReady();
    bool htcWaitReady();
    bool htcControlExchange(const uint8_t *request, uint32_t requestBytes,
                            bool expectResponse, uint8_t *response,
                            uint32_t &responseBytes);
    bool htcConnectServices();
    bool prepareWmiRx();
    bool wmiBootstrap();
    bool wmiEcho();
    bool wmiInit();
    bool wmiScan();
    bool httVersion();
    bool httRxSetup();
    bool prepareLiveState();
    bool runtimeWarmup();
    bool vdevCreate();
    bool wmiRadioSetup();
    bool vdevStart();
    bool peerCreate();
    bool authSend();
    bool authWait();
    bool assocSend();
    bool assocWait();
    bool peerAssocSend();
    bool vdevUpSend();
    bool eapolScan();
    bool prepareWpa2(const Ath10kConnectRequest &request,
                     const Ath10kCore::BssEntry &bss);
    bool wpa2Run();
    bool sendHttEthernet(const uint8_t *frame, uint32_t bytes, const char *tag);
    bool installWpaKey(bool group);
    bool authorizePeer();
    bool cryptoTest();
    bool extractEapol(uint8_t *out, size_t capacity, size_t &outLength);
    bool pollWmiMgmtAuth(uint32_t &authStatus);
    bool pollWmiMgmtAssoc(uint32_t &assocStatus, uint16_t &aid);
    bool sendHttManagement(const uint8_t *frame, uint32_t bytes, const char *tag);
    bool waitPeerMap(uint32_t timeoutMs);
    bool armRuntimeCe1();
    bool rearmRuntimeCe1();
    bool drainRuntimeCe1Credits(uint32_t timeoutMs);
    const Ath10kCore::BssEntry *selectTarget() const;
    bool prepareWmiTx();
    bool wmiSendFrame(const uint8_t *frame, uint32_t bytes);
    void drainWmiEvents();
    void parseWmiCredits(const uint8_t *raw, uint32_t bytes);
    void releaseBmiBuffers();
    void traceEvent(const char *name);

    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fBar0Map = nullptr;
    volatile UInt8 *fBar0 = nullptr;
    IOPhysicalLength fBar0Length = 0;
    bool fWakeAsserted = false;
    UInt8 fPcieCapOffset = 0;
    UInt8 fPmCapOffset = 0;

    IOMapper *fMapper = nullptr;
    Ath10kCore::DmaBuffer fCe0Src;
    Ath10kCore::DmaBuffer fCe1Dst;
    Ath10kCore::DmaBuffer fBmiRequest;
    Ath10kCore::DmaBuffer fBmiResponse;
    Ath10kCore::DmaBuffer fCe7Src;
    Ath10kCore::DmaBuffer fCe7Dst;
    Ath10kCore::DmaBuffer fCe7Bounce;
    Ath10kCore::DmaBuffer fHtcReady;
    Ath10kCore::DmaBuffer fHtcControl;
    Ath10kCore::DmaBuffer fHtcRx;
    Ath10kCore::DmaBuffer fWmiRing;
    Ath10kCore::DmaBuffer fWmiRx;
    Ath10kCore::DmaBuffer fWmiTxRing;
    Ath10kCore::DmaBuffer fWmiTxBuffer;
    Ath10kCore::DmaBuffer fHttTxRing;
    Ath10kCore::DmaBuffer fHttTxBuffer;
    Ath10kCore::DmaBuffer fHttRxPool;
    Ath10kCore::DmaBuffer fHttRxRing;
    Ath10kCore::DmaBuffer fHttRxIndex;
    Ath10kCore::DmaBuffer fAuthPacket;
    Ath10kCore::DmaBuffer fAuthFragments;
    Ath10kCore::DmaBuffer fAuthCommand;
    uint8_t fHtcTxSeq = 0;
    uint16_t fHtcCredits = 0;
    uint16_t fHtcCreditSize = 0;
    uint8_t fHtcMaxEndpoints = 0;
    uint32_t fWmiSlot = 0;
    uint32_t fFwEventCount = 0;
    bool fWmiReady = false;
    uint16_t fWmiCredits = 0;
    uint32_t fWmiCreditOverrides = 0;
    bool fWmiInitDone = false;
    bool fHttVersionDone = false;
    bool fHttRxDone = false;
    bool fRuntimeWarmupDone = false;
    bool fVdevCreated = false;
    bool fWmiRadioDone = false;
    uint32_t fScanEventCount = 0;
    uint32_t fScanBssCount = 0;
    uint32_t fScanParseErrors = 0;
    uint32_t fScanGeneration = 0;
    uint32_t fTargetIndex = 0;
    bool fTargetSet = false;
    bool fConnectReady = false;
    uint16_t fMappedPeerId = 0xffff;
    using WpaSupplicant = AthSecurity::Supplicant<Ath10kCore::KernelCrypto>;
    WpaSupplicant fSupplicant{};
    uint8_t fPsk[32]{};
    bool fPskValid = false;
    uint32_t fAuthWmiPolls = 0;
    uint32_t fAuthWmiEvents = 0;
    uint8_t fHttTxSequence = 3;
    uint16_t fHttTxId = 0;
    uint16_t fMgmtSequence = 0;
    uint32_t fAuthWmiAuthCount = 0;
    uint32_t fAuthWmiBeaconCount = 0;
    uint32_t fAuthWmiOtherCount = 0;
    uint32_t fAssocWmiEvents = 0;
    uint32_t fAssocWmiBeaconCount = 0;
    uint32_t fAssocWmiAssocCount = 0;
    uint32_t fAssocWmiOtherCount = 0;
    bool fAuthOk = false;
    Ath10kCore::M3Connection fM3;
    void *fRefConnState = nullptr;
    bool fRuntimeCe1Armed = false;
    uint32_t fRuntimeRxSlot = 0;
    uint32_t fRuntimeRxNext = 0;
    Ath10kCore::ScanCache fScanCache;
    Ath10kCore::BssEntry fScanBss[8]{};
    uint8_t fWmiMac[6] = {};
    bool fBmiPipesReady = false;
    bool fCe7PipesReady = false;
    bool fHtcArmed = false;
    uint32_t fHtcSlot = 0;
    bool fDmaQuarantine = false;
    char fTrace[1024] = {};
    uint32_t fTraceLength = 0;
};