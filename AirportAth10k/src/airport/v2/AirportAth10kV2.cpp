// SPDX-License-Identifier: GPL-3.0-or-later
#include "AirportAth10kV2.hpp"
#include <IOKit/IOLib.h>

#define super IO80211Controller
OSDefineMetaClassAndStructors(AirportAth10kV2, IO80211Controller);

namespace {
constexpr UInt16 kVendorAtheros = 0x168c;
constexpr UInt16 kDeviceQca9377 = 0x0042;
constexpr UInt16 kSubVendorSamsung = 0x144d;
constexpr UInt16 kSubDeviceSamsung = 0x4133;

void setVersion(apple80211_version_data *data, const char *text) {
    if (!data) return;
    data->version = 1;
    data->string_len = 0;
    for (UInt32 i = 0; i + 1 < APPLE80211_MAX_VERSION_LEN && text[i]; ++i) {
        data->string[i] = text[i];
        data->string_len = static_cast<UInt16>(i + 1);
    }
    data->string[data->string_len] = 0;
}
} // namespace

bool AirportAth10kV2::init(OSDictionary *properties) {
    return super::init(properties);
}

void AirportAth10kV2::free() {
    fPci = nullptr;
    super::free();
}

IOService *AirportAth10kV2::probe(IOService *provider, SInt32 *score) {
    auto *wrapper = OSDynamicCast(AirportAth10kPciWrapper, provider);
    if (!wrapper || !wrapper->pciNub) return nullptr;
    IOPCIDevice *pci = wrapper->pciNub;
    const UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = pci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = pci->configRead16(kIOPCIConfigSubSystemID);
    if (vendor != kVendorAtheros || device != kDeviceQca9377 ||
        subVendor != kSubVendorSamsung || subDevice != kSubDeviceSamsung)
        return nullptr;
    // 与参考实现一致：最后由 IO80211Controller::probe 决定 probe 结果。
    return super::probe(provider, score);
}

bool AirportAth10kV2::initLogging() {
    CCPipeOptions options = {};
    options.pipe_type = 0;
    options.log_data_type = 1;
    options.pipe_size = 0x200000;
    options.min_log_size_notify = 0xccccc;
    options.notify_threshold = 1000;
    strlcpy(options.file_name, "AirportAth10k_Logs", sizeof(options.file_name));
    strlcpy(options.name, "wlan0", sizeof(options.name));
    strlcpy(options.directory_name, "WiFi", sizeof(options.directory_name));
    options.pad9 = 0x1000000;
    options.pad10 = 2;
    fLogPipe = CCPipe::withOwnerNameCapacity(this, "io.github.airportath10k",
                                             "DriverLogs", &options);
    if (!fLogPipe || !getWorkLoop() || !fLogPipe->CCPipe::startPipe()) return false;
    CCStreamOptions loggerOptions = {};
    CCStream *logger = CCStream::withPipeAndName(fLogPipe, "AirportAth10k", &loggerOptions);
    fLogger = OSDynamicCast(CCLogStream, logger);
    if (!fLogger) { if (logger) logger->release(); return false; }

    memset(&options, 0, sizeof(options));
    options.pipe_type = 0;
    options.log_data_type = 0;
    options.pipe_size = 0x200000;
    options.min_log_size_notify = 0xccccc;
    options.notify_threshold = 1000;
    strlcpy(options.file_name, "AirportAth10k_Datapath", sizeof(options.file_name));
    strlcpy(options.directory_name, "WiFi", sizeof(options.directory_name));
    options.pad9 = (0x202800000ULL >> 32);
    options.pad10 = (0x202800000ULL & 0xffffffffULL);
    fDataPathPipe = CCPipe::withOwnerNameCapacity(this, "io.github.airportath10k",
                                                  "DatapathEvents", &options);
    if (!fDataPathPipe || !fDataPathPipe->CCPipe::startPipe()) return false;

    memset(&options, 0, sizeof(options));
    options.pipe_type = 0x200000001;
    options.log_data_type = 2;
    strlcpy(options.file_name, "StateSnapshots", sizeof(options.file_name));
    strlcpy(options.name, "0", sizeof(options.name));
    strlcpy(options.directory_name, "WiFi", sizeof(options.directory_name));
    options.pipe_size = 128;
    fSnapshotPipe = CCPipe::withOwnerNameCapacity(this, "io.github.airportath10k",
                                                  "StateSnapshots", &options);
    if (!fSnapshotPipe || !fSnapshotPipe->CCPipe::startPipe()) return false;
    CCStreamOptions faultOptions = {};
    faultOptions.stream_type = 1;
    faultOptions.console_level = 0xFFFFFFFFFFFFFFFFULL;
    fFaultStream = CCStream::withPipeAndName(fSnapshotPipe, "FaultReporter", &faultOptions);
    CCDataStream *dataStream = OSDynamicCast(CCDataStream, fFaultStream);
    if (!dataStream || !getWorkLoop()) return false;
    fCoreFaultReporter = CCFaultReporter::withStreamWorkloop(dataStream, getWorkLoop());
    if (!fCoreFaultReporter) return false;
    IO80211FaultReporter *reporter = IO80211FaultReporter::allocWithParams(fCoreFaultReporter);
    fFaultReporter = OSDynamicCast(CommonFaultReporter, reporter);
    return fFaultReporter != nullptr;
}

bool AirportAth10kV2::start(IOService *provider) {
    // 必须在 super::start 之前设置 wrapper：IO80211Controller::start
    // 会通过 getWorkLoop() 取 provider 的 IO80211WorkQueue。
    fWrapper = OSDynamicCast(AirportAth10kPciWrapper, provider);
    fPci = fWrapper ? fWrapper->pciNub : nullptr;
    setProperty("Ath10kV2WorkLoop", getWorkLoop() != nullptr);
    setProperty("Ath10kV2WorkQueue", getWorkQueue() != nullptr);
    if (!initLogging()) {
        setProperty("Ath10kV2Error", "logging");
        return false;
    }
    UInt8 builtIn = 0;
    setProperty("built-in", OSData::withBytes(&builtIn, sizeof(builtIn)));
    setProperty("DriverKitDriver", kOSBooleanFalse);
    if (!super::start(provider)) {
        setProperty("Ath10kV2Error", "super-start");
        return false;
    }
    if (!fPci) {
        setProperty("Ath10kV2Error", "no-pci");
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "pci");
    static const uint8_t placeholderMac[6] = {0x02,0x41,0x54,0x48,0x0a,0x02};
    fSkywalk = new AirportAth10kSkywalkInterface;
    if (!fSkywalk) {
        setProperty("Ath10kV2Error", "skywalk-alloc");
        super::stop(provider);
        return false;
    }
    if (!fSkywalk->init(this, placeholderMac)) {
        setProperty("Ath10kV2Error", "skywalk-init");
        fSkywalk->release(); fSkywalk = nullptr;
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "skywalk-init");
    if (!fSkywalk->attach(this)) {
        setProperty("Ath10kV2Error", "skywalk-attach");
        fSkywalk->release(); fSkywalk = nullptr;
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "skywalk-attach");
    fSkywalk->setInterfaceRole(1);
    fSkywalk->setInterfaceId(1);
    if (!attachInterface(fSkywalk, this)) {
        setProperty("Ath10kV2Error", "attach-interface");
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "attach-interface");
    if (!IONetworkController::attachInterface(&fBsdInterface, false)) {
        setProperty("Ath10kV2Error", "bsd-interface");
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "bsd-interface");
    bzero(&fRegistrationInfo, sizeof(fRegistrationInfo));
    if (!fSkywalk->initRegistrationInfo(&fRegistrationInfo, 1,
                                        sizeof(fRegistrationInfo))) {
        setProperty("Ath10kV2Error", "registration-info");
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "registration-info");
    if (!fSkywalk->mExpansionData || !fSkywalk->mExpansionData2) {
        setProperty("Ath10kV2Error", "expansion-data");
        super::stop(provider);
        return false;
    }
    fSkywalk->mExpansionData->fRegistrationInfo =
        static_cast<IOSkywalkNetworkInterface::RegistrationInfo *>(
            IOMalloc(sizeof(IOSkywalkNetworkInterface::RegistrationInfo)));
    fSkywalk->mExpansionData2->fRegistrationInfo =
        static_cast<IOSkywalkEthernetInterface::RegistrationInfo *>(
            IOMalloc(sizeof(IOSkywalkEthernetInterface::RegistrationInfo)));
    if (!fSkywalk->mExpansionData->fRegistrationInfo ||
        !fSkywalk->mExpansionData2->fRegistrationInfo) {
        setProperty("Ath10kV2Error", "registration-alloc");
        super::stop(provider);
        return false;
    }
    memcpy(fSkywalk->mExpansionData->fRegistrationInfo, &fRegistrationInfo,
           sizeof(fRegistrationInfo));
    memcpy(fSkywalk->mExpansionData2->fRegistrationInfo, &fRegistrationInfo,
           sizeof(fRegistrationInfo));
    fSkywalk->deferBSDAttach(true);
    if (!fSkywalk->start(this)) {
        setProperty("Ath10kV2Error", "skywalk-start");
        super::stop(provider);
        return false;
    }
    setProperty("Ath10kV2Stage", "skywalk-start");
    if (fBsdInterface) fBsdInterface->registerService();
    IOLog("AirportAth10kV2: skeleton attached with Skywalk interface\n");
    setProperty("Ath10kV2Skeleton", true);
    registerService();
    return true;
}

void AirportAth10kV2::stop(IOService *provider) {
    if (fSkywalk) {
        fSkywalk->stop(this);
        fSkywalk->detach(this);
        fSkywalk->release();
        fSkywalk = nullptr;
    }
    fPci = nullptr;
    fWrapper = nullptr;
    super::stop(provider);
}

IOWorkLoop *AirportAth10kV2::getWorkLoop() const {
    IOWorkLoop *loop = fWrapper ? fWrapper->getWorkLoop() : super::getWorkLoop();
    IOLog("Ath10kV2::getWorkLoop %p\n", loop);
    return loop;
}

IO80211WorkQueue *AirportAth10kV2::getWorkQueue() const {
    IO80211WorkQueue *q = fWrapper ? fWrapper->getWorkQueue() : nullptr;
    IOLog("Ath10kV2::getWorkQueue %p\n", q);
    return q;
}

bool AirportAth10kV2::isCommandProhibited(int) {
    return true;
}

IOReturn AirportAth10kV2::getHardwareAddress(IOEthernetAddress *address) {
    IOLog("Ath10kV2::getHardwareAddress\n");
    if (!address) return kIOReturnBadArgument;
    static const uint8_t mac[6] = {0x02,0x41,0x54,0x48,0x0a,0x02};
    for (unsigned i = 0; i < 6; ++i) address->bytes[i] = mac[i];
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::setMulticastMode(bool) { return kIOReturnSuccess; }
IOReturn AirportAth10kV2::setPromiscuousMode(bool) { return kIOReturnSuccess; }

UInt32 AirportAth10kV2::getFeatures() const {
    IOLog("Ath10kV2::getFeatures\n");
    // IONetworkController::start 会以 getFeatures()!=0 作为启动前提。
    return kIONetworkFeatureMultiPages;
}

const OSString *AirportAth10kV2::newVendorString() const {
    return OSString::withCString("AirportAth10k");
}

const OSString *AirportAth10kV2::newModelString() const {
    return OSString::withCString("QCA9377");
}

SInt32 AirportAth10kV2::handleCardSpecific(IO80211SkywalkInterface *,
                                           unsigned long, void *, bool) {
    return kIOReturnUnsupported;
}

IOReturn AirportAth10kV2::getDRIVER_VERSION(IO80211SkywalkInterface *,
                                            apple80211_version_data *data) {
    setVersion(data, "AirportAth10k-v2-skeleton");
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::getHARDWARE_VERSION(IO80211SkywalkInterface *,
                                              apple80211_version_data *data) {
    setVersion(data, "QCA9377");
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::getCARD_CAPABILITIES(IO80211SkywalkInterface *,
                                               apple80211_capability_data *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::getPOWER(IO80211SkywalkInterface *,
                                   apple80211_power_data *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->num_radios = 1;
    data->power_state[0] = fPowerOn ? 1 : 0;
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::setPOWER(IO80211SkywalkInterface *,
                                   apple80211_power_data *data) {
    if (!data || data->num_radios < 1) return kIOReturnBadArgument;
    fPowerOn = data->power_state[0] != 0;
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::getCOUNTRY_CODE(IO80211SkywalkInterface *,
                                          apple80211_country_code_data *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    data->cc[0] = 'C';
    data->cc[1] = 'N';
    return kIOReturnSuccess;
}

IOReturn AirportAth10kV2::setCOUNTRY_CODE(IO80211SkywalkInterface *,
                                          apple80211_country_code_data *) {
    return kIOReturnUnsupported;
}

IOReturn AirportAth10kV2::setGET_DEBUG_INFO(IO80211SkywalkInterface *,
                                            apple80211_debug_command *) {
    return kIOReturnUnsupported;
}

bool AirportAth10kV2::getLogPipes(CCPipe **logPipe, CCPipe **eventPipe,
                                  CCPipe **snapshotsPipe) {
    IOLog("Ath10kV2::getLogPipes\n");
    bool ok = false;
    if (logPipe) { *logPipe = fLogPipe; ok = fLogPipe != nullptr; }
    if (eventPipe) { *eventPipe = fDataPathPipe; ok = ok || fDataPathPipe != nullptr; }
    if (snapshotsPipe) { *snapshotsPipe = fSnapshotPipe; ok = ok || fSnapshotPipe != nullptr; }
    return ok;
}

CCLogStream *AirportAth10kV2::getLogger() const {
    return fLogger;
}

CommonFaultReporter *AirportAth10kV2::getFaultReporterFromDriver() {
    return fFaultReporter;
}
