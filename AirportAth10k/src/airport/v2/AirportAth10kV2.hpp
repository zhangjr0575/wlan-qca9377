// SPDX-License-Identifier: GPL-3.0-or-later
// macOS 15.2+ WCL/IO80211ControllerV2 最小骨架。
// 本阶段只验证 V2 controller 能编译/附着；硬件链路后续接入。
#pragma once

#include <Airport/Apple80211.h>
#include <Airport/IO80211ControllerV2.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <Airport/CCPipe.h>
#include <Airport/CCLogStream.h>
#include <Airport/CCStream.h>
#include <Airport/CCDataPipe.h>
#include <Airport/macOS15/FaultReporter.h>
#include "AirportAth10kPciWrapper.hpp"
#include "AirportAth10kSkywalkInterface.hpp"

class AirportAth10kV2 : public IO80211Controller {
    OSDeclareDefaultStructors(AirportAth10kV2)
public:
    bool init(OSDictionary *properties) override;
    void free() override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override;
    IO80211WorkQueue *getWorkQueue() const override;

    bool isCommandProhibited(int command) override;
    IOReturn getHardwareAddress(IOEthernetAddress *address) override;
    IOReturn setMulticastMode(bool enabled) override;
    IOReturn setPromiscuousMode(bool enabled) override;
    UInt32 getFeatures() const override;
    const OSString *newVendorString() const override;
    const OSString *newModelString() const override;
    SInt32 handleCardSpecific(IO80211SkywalkInterface *interface,
                              unsigned long command, void *data,
                              bool set) override;
    IOReturn getDRIVER_VERSION(IO80211SkywalkInterface *,
                               apple80211_version_data *) override;
    IOReturn getHARDWARE_VERSION(IO80211SkywalkInterface *,
                                 apple80211_version_data *) override;
    IOReturn getCARD_CAPABILITIES(IO80211SkywalkInterface *,
                                  apple80211_capability_data *) override;
    IOReturn getPOWER(IO80211SkywalkInterface *,
                      apple80211_power_data *) override;
    IOReturn setPOWER(IO80211SkywalkInterface *,
                      apple80211_power_data *) override;
    IOReturn getCOUNTRY_CODE(IO80211SkywalkInterface *,
                             apple80211_country_code_data *) override;
    IOReturn setCOUNTRY_CODE(IO80211SkywalkInterface *,
                             apple80211_country_code_data *) override;
    IOReturn setGET_DEBUG_INFO(IO80211SkywalkInterface *,
                               apple80211_debug_command *) override;
    CCLogStream *getLogger() const override;
    CommonFaultReporter *getFaultReporterFromDriver() override;
    bool getLogPipes(CCPipe **logPipe, CCPipe **eventPipe,
                     CCPipe **snapshotsPipe) override;

private:
    AirportAth10kPciWrapper *fWrapper = nullptr;
    bool initLogging();
    IOPCIDevice *fPci = nullptr;
    CCPipe *fLogPipe = nullptr;
    CCPipe *fDataPathPipe = nullptr;
    CCPipe *fSnapshotPipe = nullptr;
    CCLogStream *fLogger = nullptr;
    CCStream *fFaultStream = nullptr;
    CCFaultReporter *fCoreFaultReporter = nullptr;
    CommonFaultReporter *fFaultReporter = nullptr;
    AirportAth10kSkywalkInterface *fSkywalk = nullptr;
    IONetworkInterface *fBsdInterface = nullptr;
    IOSkywalkEthernetInterface::RegistrationInfo fRegistrationInfo = {};
    bool fPowerOn = true;
};
