// SPDX-License-Identifier: GPL-3.0-or-later
#include "AirportAth10kEthernetInterface.hpp"
#include <IOKit/IOLib.h>
#include <net/if.h>
#include <net/if_ether.h>

#define super IOEthernetInterface
OSDefineMetaClassAndStructors(AirportAth10kEthernetInterface, IOEthernetInterface);

bool AirportAth10kEthernetInterface::initWithSkywalkInterfaceAndProvider(
    IONetworkController *controller, IO80211SkywalkInterface *interface) {
    if (!super::init(controller)) return false;
    fInterface = interface;
    fAttached = false;
    return true;
}

IOReturn AirportAth10kEthernetInterface::attachToDataLinkLayer(
    IOOptionBits options, void *parameter) {
    IOReturn result = super::attachToDataLinkLayer(options, parameter);
    if (result != kIOReturnSuccess || !fInterface) return result;

    UInt8 builtIn = 0;
    fInterface->setProperty("built-in", OSData::withBytes(&builtIn, sizeof(builtIn)));
    char name[IFNAMSIZ] = {};
    if (getIfnet()) {
        snprintf(name, sizeof(name), "%s%u", ifnet_name(getIfnet()), ifnet_unit(getIfnet()));
        fInterface->setProperty("IOInterfaceName", OSString::withCString(name));
        fInterface->setProperty(kIOInterfaceUnit,
                                OSNumber::withNumber(ifnet_unit(getIfnet()), 8));
        fInterface->setProperty(kIOInterfaceNamePrefix,
                                OSString::withCString(ifnet_name(getIfnet())));
    }
    fInterface->registerService();
    fAttached = true;
    return kIOReturnSuccess;
}

void AirportAth10kEthernetInterface::detachFromDataLinkLayer(
    IOOptionBits options, void *parameter) {
    super::detachFromDataLinkLayer(options, parameter);
    fAttached = false;
}

IOService *AirportAth10kEthernetInterface::getProvider() const {
    // itlwm workaround：避免 Skywalk family 对 IOEthernetInterface provider
    // 的 instance cast panic。
    return fAttached && fInterface ? fInterface : super::getProvider();
}

UInt32 AirportAth10kEthernetInterface::inputPacket(
    mbuf_t packet, UInt32 length, IOOptionBits options, void *param) {
    if (!packet) return 0;
    return super::inputPacket(packet, length, options, param);
}
