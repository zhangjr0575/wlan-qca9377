// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// macOS 14/15.1 legacy IO80211 适配骨架。
//
// 注意：这不是可用的 Wi-Fi 驱动。当前版本只验证：
//   1) PCI 匹配与 BAR0 访问；
//   2) IO80211Controller / IO80211Interface 的对象创建与销毁；
//   3) apple80211 ioctl 分发的编译期 ABI。
// 固件引导、扫描、关联、数据面在 M1–M4 实现。

#pragma once

#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/network/IOEthernetController.h>
#include <Airport/Apple80211.h>

#include "Ath10kTypes.hpp"

class AirportAth10kInterface;

class AirportAth10k : public IO80211Controller {
    OSDeclareDefaultStructors(AirportAth10k)

public:
    bool init(OSDictionary *properties) override;
    void free() override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    IONetworkInterface *createInterface() override;
    bool configureInterface(IONetworkInterface *netif) override;

    IOReturn getHardwareAddress(IOEthernetAddress *addr) override;
    IOReturn enable(IONetworkInterface *netif) override;
    IOReturn disable(IONetworkInterface *netif) override;
    UInt32 outputPacket(mbuf_t packet, void *param) override;

    SInt32 apple80211Request(unsigned int request_type, int request_number,
                             IO80211Interface *interface, void *data) override;

    // IO80211Controller 纯虚函数
    SInt32 stopDMA() override { return kIOReturnSuccess; }
    UInt32 hardwareOutputQueueDepth(IO80211Interface *) override { return 256; }
    SInt32 performCountryCodeOperation(IO80211Interface *, IO80211CountryCodeOp) override {
        return kIOReturnSuccess;
    }
    SInt32 enableFeature(IO80211FeatureCode code, void *) override {
        return code == kIO80211Feature80211n ? kIOReturnSuccess : kIOReturnUnsupported;
    }

private:
    bool mapBar0();
    void unmapBar0();
    UInt32 readRegister32(UInt32 offset) const;
    void readIdentity();

    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fBar0Map = nullptr;
    volatile UInt8 *fBar0 = nullptr;
    IOPhysicalLength fBar0Length = 0;

    UInt16 fVendorId = 0;
    UInt16 fDeviceId = 0;
    UInt16 fSubsystemVendorId = 0;
    UInt16 fSubsystemId = 0;
    UInt8  fRevisionId = 0;
    UInt32 fChipId = 0xffffffffu;
    UInt8  fChipRevision = 0xff;

    IOEthernetAddress fMac{};
    bool fMacValid = false;
    bool fInterfaceAttached = false;
    AirportAth10kInterface *fNetIf = nullptr;
};