// SPDX-License-Identifier: GPL-3.0-or-later
// V2 Ethernet provider shim：getProvider() 在 attach 后伪装成 Skywalk interface。
#pragma once

#include <Airport/Apple80211.h>
#include <Airport/IO80211SkywalkInterface.h>
#include <IOKit/network/IOEthernetInterface.h>

class AirportAth10kEthernetInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(AirportAth10kEthernetInterface)
public:
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override;
    void detachFromDataLinkLayer(IOOptionBits options, void *parameter) override;
    IOService *getProvider() const override;
    UInt32 inputPacket(mbuf_t packet, UInt32 length = 0,
                       IOOptionBits options = 0, void *param = nullptr) override;

    bool initWithSkywalkInterfaceAndProvider(IONetworkController *controller,
                                             IO80211SkywalkInterface *interface);

private:
    IO80211SkywalkInterface *fInterface = nullptr;
    bool fAttached = false;
};
