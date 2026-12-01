// SPDX-License-Identifier: GPL-3.0-or-later
#include "AirportAth10kPciWrapper.hpp"
#include <IOKit/IOLib.h>
#include <Airport/IO80211WorkQueue.h>

#define super IOService
OSDefineMetaClassAndStructors(AirportAth10kPciWrapper, IOService);

namespace {
constexpr UInt16 kVendorAtheros = 0x168c;
constexpr UInt16 kDeviceQca9377 = 0x0042;
constexpr UInt16 kSubVendorSamsung = 0x144d;
constexpr UInt16 kSubDeviceSamsung = 0x4133;

IOPMPowerState gPowerStates[2] = {
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};
} // namespace

IOService *AirportAth10kPciWrapper::probe(IOService *provider, SInt32 *score) {
    super::probe(provider, score);
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (pci->configRead16(kIOPCIConfigVendorID) != kVendorAtheros ||
        pci->configRead16(kIOPCIConfigDeviceID) != kDeviceQca9377 ||
        pci->configRead16(kIOPCIConfigSubSystemVendorID) != kSubVendorSamsung ||
        pci->configRead16(kIOPCIConfigSubSystemID) != kSubDeviceSamsung)
        return nullptr;
    pciNub = pci;
    if (score) *score += 1000;
    return this;
}

bool AirportAth10kPciWrapper::start(IOService *provider) {
    if (!super::start(provider)) return false;
    fWorkLoop = IO80211WorkQueue::workQueue();
    if (!fWorkLoop) {
        super::stop(provider);
        return false;
    }
    setProperty("built-in", OSData::withBytes("\0", 1));
    setProperty("Ath10kWrapperWorkLoop", fWorkLoop != nullptr);
    PMinit();
    registerPowerDriver(this, gPowerStates, 2);
    provider->joinPMtree(this);
    registerService();
    return true;
}

void AirportAth10kPciWrapper::stop(IOService *provider) {
    PMstop();
    if (fWorkLoop) {
        fWorkLoop->release();
        fWorkLoop = nullptr;
    }
    pciNub = nullptr;
    super::stop(provider);
}

IOWorkLoop *AirportAth10kPciWrapper::getWorkLoop() const {
    return fWorkLoop;
}

IO80211WorkQueue *AirportAth10kPciWrapper::getWorkQueue() const {
    return static_cast<IO80211WorkQueue *>(fWorkLoop);
}

IOReturn AirportAth10kPciWrapper::setPowerState(unsigned long, IOService *) {
    return IOPMAckImplied;
}

bool AirportAth10kPciWrapper::open(IOService *forClient, IOOptionBits options, void *arg) {
    IOLog("AirportAth10kPciWrapper::open client=%p\n", forClient);
    return true;
}

void AirportAth10kPciWrapper::close(IOService *forClient, IOOptionBits options) {
}
