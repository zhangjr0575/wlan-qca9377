// SPDX-License-Identifier: GPL-3.0-or-later
// V2 provider wrapper：持有真正的 IOPCIDevice，供 IO80211Controller 匹配。
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>

class IO80211WorkQueue;

class AirportAth10kPciWrapper : public IOService {
    OSDeclareDefaultStructors(AirportAth10kPciWrapper)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override;
    IO80211WorkQueue *getWorkQueue() const;
    IOReturn setPowerState(unsigned long powerStateOrdinal,
                           IOService *whatDevice) override;
    bool open(IOService *forClient, IOOptionBits options, void *arg) override;
    void close(IOService *forClient, IOOptionBits options) override;

    IOPCIDevice *pciNub = nullptr;

private:
    IOWorkLoop *fWorkLoop = nullptr;
};
