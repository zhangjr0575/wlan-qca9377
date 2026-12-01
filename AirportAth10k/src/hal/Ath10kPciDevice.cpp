// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kPciDevice.hpp"
#include "Ath10kRegisters.hpp"
#include "Ath10kTypes.hpp"
#include "Ath10kFirmware.hpp"
#include "Ath10kBmiBoot.hpp"
#include "Ath10kDiagConfig.hpp"
#include "Ath10kHtcCodec.hpp"
#include "Ath10kWmiCodec.hpp"
#include "Ath10kDiagUserClient.hpp"
#include "Ath10kBssParser.hpp"
#include "Ath10kConnection.hpp"
#include "Ath10kWMI.hpp"
#include "Ath10kPsk.hpp"

#include <string.h>

#include <IOKit/IOLib.h>

using namespace Ath10kCore;

#ifndef ATH10K_BOOTPROBE_BMI
#define ATH10K_BOOTPROBE_BMI 0
#endif
#ifndef ATH10K_BOOTPROBE_UPLOAD
#define ATH10K_BOOTPROBE_UPLOAD 0
#endif
#ifndef ATH10K_BOOTPROBE_OTP
#define ATH10K_BOOTPROBE_OTP 0
#endif
#ifndef ATH10K_BOOTPROBE_FIRMWARE
#define ATH10K_BOOTPROBE_FIRMWARE 0
#endif

#if ATH10K_BOOTPROBE_UPLOAD
bool ath10kBuildPayloadProfile(Ath10kCore::FirmwareProfile &out);
#endif

namespace {

class PciBmiTransport : public Ath10kCore::BmiTransport {
public:
    explicit PciBmiTransport(Ath10kPciDevice &device) : device_(device) {}
    bool exchange(const uint8_t *request, uint32_t requestLength,
                  uint8_t *response, uint32_t &responseLength) override {
        return device_.bmiExchange(request, requestLength, response, responseLength);
    }
    bool send(const uint8_t *request, uint32_t requestLength) override {
        return device_.bmiSendOnly(request, requestLength);
    }

private:
    Ath10kPciDevice &device_;
};

} // namespace

#define super IOService
OSDefineMetaClassAndStructors(Ath10kPciDevice, IOService);

IOService *Ath10kPciDevice::probe(IOService *provider, SInt32 *score) {
    super::probe(provider, score);
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;

    pci->setProperty("Ath10kBootProbeProbe", "called");

    const UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = pci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = pci->configRead16(kIOPCIConfigSubSystemID);

    IOLog("Ath10kPciDevice: probe %04x:%04x subsystem %04x:%04x\n",
          vendor, device, subVendor, subDevice);

    if (vendor != kVendorAtheros ||
        device != kDeviceQca9377 ||
        subVendor != kSubsystemVendorSamsung ||
        subDevice != kSubsystemDeviceSamsung) {
        return nullptr;
    }
    if (score) *score += 1200;
    return this;
}

bool Ath10kPciDevice::start(IOService *provider) {
    if (!super::start(provider)) return false;

    IOLog("Ath10kPciDevice: ===== M1 boot probe start =====\n");
#if ATH10K_BOOTPROBE_FIRMWARE
    IOLog("Ath10kPciDevice: board+OTP+firmware build ENABLED\n");
    setProperty("Ath10kBootProbeFirmwareBuild", true);
#elif ATH10K_BOOTPROBE_OTP
    IOLog("Ath10kPciDevice: board+OTP build ENABLED\n");
    setProperty("Ath10kBootProbeOtpBuild", true);
#elif ATH10K_BOOTPROBE_UPLOAD
    IOLog("Ath10kPciDevice: board upload build ENABLED\n");
    setProperty("Ath10kBootProbeUploadBuild", true);
#elif ATH10K_BOOTPROBE_BMI
    IOLog("Ath10kPciDevice: BMI diagnostic build ENABLED\n");
    setProperty("Ath10kBootProbeBmiBuild", true);
#else
    IOLog("Ath10kPciDevice: safe build (BMI disabled)\n");
    setProperty("Ath10kBootProbeBmiBuild", false);
#endif
    fTrace[0] = '\0';
    fTraceLength = 0;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) {
        super::stop(provider);
        return false;
    }
    fPci->setProperty("Ath10kBootProbeStart", "entered");
    if (!fPci->open(this)) {
        IOLog("Ath10kPciDevice: open failed\n");
        fPci = nullptr;
        super::stop(provider);
        return false;
    }
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);
    IOLog("Ath10kPciDevice: PCI memory/bus-master enabled\n");
    fPci->setProperty("Ath10kBootProbeOpen", "ok");
    forceD0();
    disableAspm();
    waitForPcieLink(3000);
    IOSleep(200);

    // 开机阶段 PCIe link 可能还没 ready；等 vendor/device 可读后再碰 BAR0。
    bool idsReady = false;
    UInt16 waitVendor = 0xffff, waitDevice = 0xffff;
    for (UInt32 i = 0; i < 200; ++i) {
        waitVendor = fPci->configRead16(kIOPCIConfigVendorID);
        waitDevice = fPci->configRead16(kIOPCIConfigDeviceID);
        if (waitVendor == kVendorAtheros && waitDevice == kDeviceQca9377) {
            idsReady = true;
            break;
        }
        IOSleep(10);
    }
    fPci->setProperty("Ath10kBootProbeWaitVendor", waitVendor, 16);
    fPci->setProperty("Ath10kBootProbeWaitDevice", waitDevice, 16);
    if (!idsReady) {
        IOLog("Ath10kPciDevice: PCI IDs not ready after wait: %04x:%04x\n",
              waitVendor, waitDevice);
        fPci->setProperty("Ath10kBootProbeWait", "timeout");
        cleanupStart(provider);
        return false;
    }
    fPci->setProperty("Ath10kBootProbeWait", "ready");

    const UInt16 vendor = fPci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = fPci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = fPci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = fPci->configRead16(kIOPCIConfigSubSystemID);
    const UInt8 pciRevision = fPci->configRead8(kIOPCIConfigRevisionID);
    setProperty("Ath10kBootProbeVendor", vendor, 16);
    setProperty("Ath10kBootProbeDevice", device, 16);
    setProperty("Ath10kBootProbeSubsystemVendor", subVendor, 16);
    setProperty("Ath10kBootProbeSubsystem", subDevice, 16);
    setProperty("Ath10kBootProbePciRevision", pciRevision, 8);
    IOLog("Ath10kPciDevice: identity %04x:%04x subsystem %04x:%04x pci-rev=%u\n",
          vendor, device, subVendor, subDevice, pciRevision);
    traceEvent("probe-match");

    if (!mapBar0()) {
        fPci->setProperty("Ath10kBootProbeBar0", "failed");
        IOLog("Ath10kPciDevice: BAR0 map failed\n");
        setProperty("Ath10kBootProbeError", "bar0-map-failed");
        cleanupStart(provider);
        return false;
    }
    setProperty("Ath10kBootProbeBar0Length", static_cast<UInt64>(fBar0Length), 64);
    fPci->setProperty("Ath10kBootProbeBar0", "ok");
    {
        UInt32 preChip = 0, preFw = 0;
        read32(Ath10kCore::Reg::chipIdOffset(), preChip);
        read32(Ath10kCore::Reg::kFwIndicator, preFw);
        fPci->setProperty("Ath10kBootProbeChipIdBefore", preChip, 32);
        fPci->setProperty("Ath10kBootProbeFwBefore", preFw, 32);
        IOLog("Ath10kPciDevice: pre-wake chipId=0x%08x fw=0x%08x\n", preChip, preFw);
    }
    IOLog("Ath10kPciDevice: BAR0 mapped length=0x%x virt=%p\n",
          static_cast<unsigned>(fBar0Length), fBar0);
    traceEvent("bar0-ok");

    IOLog("Ath10kPciDevice: [stage] wake\n");
    if (!wakeTarget()) {
        fPci->setProperty("Ath10kBootProbeWake", "failed");
        traceEvent("wake-fail");
        setProperty("Ath10kBootProbeError", "wake-failed");
        cleanupStart(provider);
        return false;
    }
    fPci->setProperty("Ath10kBootProbeWake", "ok");
    {
        UInt32 postChip = 0, postFw = 0;
        read32(Ath10kCore::Reg::chipIdOffset(), postChip);
        read32(Ath10kCore::Reg::kFwIndicator, postFw);
        fPci->setProperty("Ath10kBootProbeChipIdAfterWake", postChip, 32);
        fPci->setProperty("Ath10kBootProbeFwAfterWake", postFw, 32);
        IOLog("Ath10kPciDevice: post-wake chipId=0x%08x fw=0x%08x\n", postChip, postFw);
    }
    IOLog("Ath10kPciDevice: [stage] cold-reset\n");
    if (!coldResetTarget()) {
        traceEvent("cold-reset-fail");
        setProperty("Ath10kBootProbeError", "cold-reset-failed");
        cleanupStart(provider);
        return false;
    }
    IOLog("Ath10kPciDevice: [stage] rewake\n");
    if (!wakeTarget()) {
        setProperty("Ath10kBootProbeError", "rewake-failed");
        cleanupStart(provider);
        return false;
    }
    IOLog("Ath10kPciDevice: [stage] target-init\n");
    if (!waitForTargetInit()) {
        fPci->setProperty("Ath10kBootProbeTargetInit", "timeout");
        traceEvent("target-init-timeout");
        setProperty("Ath10kBootProbeError", "target-init-timeout");
        cleanupStart(provider);
        return false;
    }

    UInt32 postChipId = 0;
    UInt8 postRevision = 0xff;
    if (!readChipId(postChipId, postRevision)) {
        IOLog("Ath10kPciDevice: post-reset chip ID read failed\n");
        traceEvent("chip-id-fail");
        setProperty("Ath10kBootProbeError", "post-chip-id-invalid");
        cleanupStart(provider);
        return false;
    }

    UInt32 fwIndicator = 0;
    read32(Ath10kCore::Reg::kFwIndicator, fwIndicator);

#if ATH10K_BOOTPROBE_BMI
    IOLog("Ath10kPciDevice: [stage] bmi-pipes\n");
    bool bmiOk = false;
    // Linux/Ath10kMac: CE pipes -> CE7 init_config -> wake CPU -> BMI.
    if (!prepareBmiPipes()) {
        traceEvent("bmi-pipes-fail");
        setProperty("Ath10kBootProbeError", "bmi-pipes-failed");
        IOLog("Ath10kPciDevice: BMI pipes preparation failed\n");
    } else if (!prepareCe7Pipes()) {
        setProperty("Ath10kBootProbeError", "ce7-pipes-failed");
        IOLog("Ath10kPciDevice: CE7 pipes preparation failed\n");
    } else if (!runInitConfig()) {
        setProperty("Ath10kBootProbeError", "init-config-failed");
        IOLog("Ath10kPciDevice: init_config failed\n");
    } else if (!wakeTargetCpuForBmi()) {
        setProperty("Ath10kBootProbeError", "bmi-wake-cpu-failed");
        IOLog("Ath10kPciDevice: BMI wake CPU failed\n");
    } else if ((setProperty("Ath10kBootProbeBmiCall", true), !bmiGetTargetInfo())) {
        traceEvent("bmi-fail");
        setProperty("Ath10kBootProbeError", "bmi-get-target-info-failed");
        IOLog("Ath10kPciDevice: BMI GET_TARGET_INFO failed\n");
    } else {
        bmiOk = true;
        setProperty("Ath10kBootProbeBmiOk", true);
        uint8_t hostInterest[8];
        uint32_t boardAddress = 0;
        bool boardInitialized = false;
        if (bmiReadMemory(kHostInterestBoardDataAddress, hostInterest,
                          sizeof(hostInterest))) {
            boardAddress = readLe32(hostInterest);
            boardInitialized = readLe32(hostInterest + 4) != 0;
            setProperty("Ath10kBootProbeBoardAddress", boardAddress, 32);
            setProperty("Ath10kBootProbeBoardInitialized", boardInitialized);
            traceEvent("hi-board-ok");
            IOLog("Ath10kPciDevice: HI board-data=0x%08x initialized=%u\n",
                  boardAddress, boardInitialized ? 1u : 0u);
#if ATH10K_BOOTPROBE_UPLOAD
            bool boardReady = boardInitialized;
            if (boardAddress) {
                if (bmiUploadBoard()) {
                    boardReady = true;
                    setProperty("Ath10kBootProbeBoardUploadOk", true);
                    traceEvent("board-upload-ok");
                } else {
                    setProperty("Ath10kBootProbeError", "board-upload-failed");
                    traceEvent("board-upload-fail");
                }
            }
#if ATH10K_BOOTPROBE_OTP
            bool otpReady = false;
            if (boardReady) {
                if (bmiUploadOtp()) {
                    otpReady = true;
                    setProperty("Ath10kBootProbeOtpOk", true);
                    traceEvent("otp-ok");
                } else {
                    setProperty("Ath10kBootProbeError", "otp-upload-failed");
                    traceEvent("otp-fail");
                }
            }
#if ATH10K_BOOTPROBE_FIRMWARE
            if (otpReady) {
                if (bmiUploadFirmware()) {
                    setProperty("Ath10kBootProbeFirmwareOk", true);
                    traceEvent("firmware-ok");
                    if (!htcArmReady()) {
                        setProperty("Ath10kBootProbeError", "htc-arm-failed");
                        traceEvent("htc-arm-fail");
                    } else if (!bmiDone()) {
                        setProperty("Ath10kBootProbeError", "bmi-done-failed");
                        traceEvent("bmi-done-fail");
                    } else if (!htcWaitReady()) {
                        setProperty("Ath10kBootProbeError", "htc-ready-failed");
                        traceEvent("htc-ready-fail");
                    } else if (!htcConnectServices()) {
                        setProperty("Ath10kBootProbeError", "htc-services-failed");
                        traceEvent("htc-services-fail");
                    } else if (!wmiBootstrap()) {
                        setProperty("Ath10kBootProbeError", "wmi-bootstrap-failed");
                        traceEvent("wmi-bootstrap-fail");
                    } else {
                        traceEvent("wmi-ready-ok");
                    }
                } else {
                    setProperty("Ath10kBootProbeError", "firmware-upload-failed");
                    traceEvent("firmware-fail");
                }
            }
#endif
#endif
#endif
        } else {
            setProperty("Ath10kBootProbeError", "hi-board-read-failed");
            traceEvent("hi-board-fail");
            IOLog("Ath10kPciDevice: HI board-data read failed\n");
        }
        setProperty("Ath10kBootProbeStage", "bmi-ok");
    }
    (void)bmiOk;
#endif

    setProperty("Ath10kBootProbePostChipId", postChipId, 32);
    setProperty("Ath10kBootProbePostChipRevision", postRevision, 8);
    setProperty("Ath10kBootProbeFwIndicator", fwIndicator, 32);
    setProperty("Ath10kBootProbeExpectedChipRevision", 1, 8);
    setProperty("Ath10kBootProbeStage", "target-init-ok");
    fPci->setProperty("Ath10kBootProbeTargetInit", "ok");
    fPci->setProperty("Ath10kBootProbeStage", "target-init-ok");

    IOLog("Ath10kPciDevice: [stage] target-init-ok, post-reset chipId=0x%08x revision=%u fw-indicator=0x%08x\n",
          postChipId, postRevision, fwIndicator);
    if (postRevision != kQca9377Hw11Rev) {
        IOLog("Ath10kPciDevice: WARNING expected QCA9377 hw1.1 (revision 1)\n");
    }

    // 诊断结束：释放 wake，保持设备空闲；不下载固件。
    IOLog("Ath10kPciDevice: ===== M1 boot probe done =====\n");
    releaseWake();
    registerService();
    return true;
}

void Ath10kPciDevice::cleanupStart(IOService *provider) {
    IOLog("Ath10kPciDevice: cleanupStart (releasing wake/DMA/BAR0)\n");
    releaseWake();
    releaseBmiBuffers();
    unmapBar0();
    if (fPci) {
        fPci->close(this);
        fPci = nullptr;
    }
    super::stop(provider);
}

void Ath10kPciDevice::stop(IOService *provider) {
    IOLog("Ath10kPciDevice: stop (unload)\n");
    releaseWake();
    releaseBmiBuffers();
    unmapBar0();
    if (fPci) {
        fPci->close(this);
        fPci = nullptr;
    }
    super::stop(provider);
}

void Ath10kPciDevice::free() {
    releaseWake();
    releaseBmiBuffers();
    unmapBar0();
    super::free();
}

bool Ath10kPciDevice::mapBar0() {
    if (!fPci) return false;
    fBar0Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!fBar0Map) {
        IOLog("Ath10kPciDevice: mapDeviceMemoryWithRegister(BAR0) failed\n");
        return false;
    }
    fBar0Length = fBar0Map->getLength();
    fBar0 = reinterpret_cast<volatile UInt8 *>(fBar0Map->getVirtualAddress());
    if (fBar0Length < 0x40000) {
        IOLog("Ath10kPciDevice: BAR0 too short length=0x%x need=0x40000\n",
              static_cast<unsigned>(fBar0Length));
        return false;
    }
    return fBar0 != nullptr;
}

void Ath10kPciDevice::unmapBar0() {
    if (fBar0Map) {
        fBar0Map->release();
        fBar0Map = nullptr;
    }
    fBar0 = nullptr;
    fBar0Length = 0;
}

bool Ath10kPciDevice::read32(UInt32 offset, UInt32 &value) const {
    if (!fBar0 || offset + 4 > fBar0Length) return false;
    value = OSReadLittleInt32(const_cast<UInt8 *>(fBar0), offset);
    OSSynchronizeIO();
    return true;
}

bool Ath10kPciDevice::write32(UInt32 offset, UInt32 value) const {
    if (!fBar0 || offset + 4 > fBar0Length) return false;
    OSWriteLittleInt32(const_cast<UInt8 *>(fBar0), offset, value);
    OSSynchronizeIO();
    return true;
}

bool Ath10kPciDevice::forceD0() {
    // Find PCI PM capability (id 0x01), force PMCSR power state to D0.
    const UInt16 status = fPci->configRead16(0x06);
    if ((status & 0x0010u) == 0) {
        fPci->setProperty("Ath10kBootProbePm", "no-cap-list");
        return false;
    }
    UInt8 ptr = static_cast<UInt8>(fPci->configRead8(0x34) & 0xfc);
    for (UInt32 guard = 0; ptr && guard < 48; ++guard) {
        const UInt8 id = fPci->configRead8(ptr);
        if (id == 0x01) {
            fPmCapOffset = ptr;
            break;
        }
        ptr = static_cast<UInt8>(fPci->configRead8(ptr + 1) & 0xfc);
    }
    if (!fPmCapOffset) {
        fPci->setProperty("Ath10kBootProbePm", "no-pm-cap");
        return false;
    }
    const UInt16 before = fPci->configRead16(static_cast<UInt8>(fPmCapOffset + 4));
    if ((before & 0x0003u) != 0) {
        fPci->configWrite16(static_cast<UInt8>(fPmCapOffset + 4),
                            static_cast<UInt16>(before & ~0x0003u));
    }
    const UInt16 after = fPci->configRead16(static_cast<UInt8>(fPmCapOffset + 4));
    fPci->setProperty("Ath10kBootProbePmBefore", before, 16);
    fPci->setProperty("Ath10kBootProbePmAfter", after, 16);
    const bool ok = (after & 0x0003u) == 0;
    fPci->setProperty("Ath10kBootProbePm", ok ? "D0" : "failed");
    IOLog("Ath10kPciDevice: PMCSR %s before=0x%04x after=0x%04x\n",
          ok ? "D0" : "FAILED", before, after);
    return ok;
}

bool Ath10kPciDevice::disableAspm() {
    // PCIe capability list: status bit 4, config 0x34, cap id 0x10.
    const UInt16 status = fPci->configRead16(0x06);
    if ((status & 0x0010u) == 0) {
        fPci->setProperty("Ath10kBootProbeAspm", "no-cap-list");
        return false;
    }
    UInt8 ptr = static_cast<UInt8>(fPci->configRead8(0x34) & 0xfc);
    UInt8 pcieCap = 0;
    for (UInt32 guard = 0; ptr && guard < 48; ++guard) {
        const UInt8 id = fPci->configRead8(ptr);
        if (id == 0x10) {
            pcieCap = ptr;
            break;
        }
        ptr = static_cast<UInt8>(fPci->configRead8(ptr + 1) & 0xfc);
    }
    if (!pcieCap) {
        fPci->setProperty("Ath10kBootProbeAspm", "no-pcie-cap");
        return false;
    }
    fPcieCapOffset = pcieCap;
    const UInt8 offset = static_cast<UInt8>(pcieCap + 0x10);
    const UInt16 before = fPci->configRead16(offset);
    const UInt16 desired = static_cast<UInt16>(before & ~0x0003u);
    fPci->configWrite16(offset, desired);
    const UInt16 after = fPci->configRead16(offset);
    fPci->setProperty("Ath10kBootProbeAspmBefore", before, 16);
    fPci->setProperty("Ath10kBootProbeAspmAfter", after, 16);
    const bool ok = (after & 0x0003u) == 0;
    fPci->setProperty("Ath10kBootProbeAspm", ok ? "off" : "failed");
    IOLog("Ath10kPciDevice: PCIe ASPM %s before=0x%04x after=0x%04x\n",
          ok ? "off" : "FAILED", before, after);
    return ok;
}

bool Ath10kPciDevice::waitForPcieLink(uint32_t timeoutMs) {
    if (!fPci || !fPcieCapOffset) {
        if (fPci) fPci->setProperty("Ath10kBootProbeLink", "no-cap");
        return false;
    }
    UInt16 status = 0;
    for (uint32_t elapsed = 0; elapsed <= timeoutMs; elapsed += 10) {
        status = fPci->configRead16(static_cast<UInt8>(fPcieCapOffset + 0x12));
        if (status & 0x2000u) {
            fPci->setProperty("Ath10kBootProbeLink", "up");
            fPci->setProperty("Ath10kBootProbeLinkStatus", status, 16);
            IOLog("Ath10kPciDevice: PCIe link up status=0x%04x after %u ms\n",
                  status, elapsed);
            return true;
        }
        IOSleep(10);
    }
    fPci->setProperty("Ath10kBootProbeLink", "down");
    fPci->setProperty("Ath10kBootProbeLinkStatus", status, 16);
    IOLog("Ath10kPciDevice: PCIe link down status=0x%04x after %u ms\n",
          status, timeoutMs);
    return false;
}

bool Ath10kPciDevice::wakeTarget() {
    using namespace Ath10kCore::Reg;
    UInt32 rtc = 0xffffffffu;
    if (!read32(rtcStateOffset(), rtc)) return false;
    IOLog("Ath10kPciDevice: RTC_STATE before=0x%08x\n", rtc);

    // Linux __ath10k_pci_wake() 即使已 awake 也会再次 assert SOC_WAKE。
    if (!write32(socWakeOffset(), kSocWakeMask)) return false;
    fWakeAsserted = true;

    UInt32 totalDelay = 0;
    UInt32 delay = 5;
    while (totalDelay < kWakeTimeoutUs) {
        if (!read32(rtcStateOffset(), rtc)) return false;
        if (rtcStateValue(rtc) == kRtcStateValueOn) {
            IOLog("Ath10kPciDevice: awake after %u us (RTC_STATE=0x%08x)\n",
                  totalDelay, rtc);
            traceEvent("wake-ok");
            return true;
        }
        IODelay(delay);
        totalDelay += delay;
        if (delay < 50) delay += 5;
    }
    IOLog("Ath10kPciDevice: wake timeout RTC_STATE=0x%08x\n", rtc);
    return false;
}

void Ath10kPciDevice::releaseWake() {
    if (!fWakeAsserted) return;
    if (write32(Ath10kCore::Reg::socWakeOffset(), Ath10kCore::Reg::kSocWakeReset))
        IOLog("Ath10kPciDevice: SOC_WAKE released\n");
    fWakeAsserted = false;
}

bool Ath10kPciDevice::coldResetTarget() {
    using namespace Ath10kCore::Reg;
    const UInt32 offset = globalResetOffset();
    UInt32 before = 0;
    if (!read32(offset, before)) {
        IOLog("Ath10kPciDevice: cold reset read SOC_GLOBAL_RESET failed\n");
        return false;
    }
    if (before == 0xffffffffu) {
        IOLog("Ath10kPciDevice: cold reset SOC_GLOBAL_RESET invalid 0xffffffff\n");
        return false;
    }
    IOLog("Ath10kPciDevice: cold reset SOC_GLOBAL_RESET 0x%08x\n", before);
    if (!write32(offset, before | kGlobalResetMask)) {
        IOLog("Ath10kPciDevice: cold reset assert write failed\n");
        return false;
    }
    IOSleep(kColdResetDelayMs);
    if (!write32(offset, before & ~kGlobalResetMask)) {
        IOLog("Ath10kPciDevice: cold reset deassert write failed\n");
        return false;
    }
    IOSleep(kColdResetDelayMs);
    if (fPci) {
        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);
    }
    IOLog("Ath10kPciDevice: cold reset pulse complete\n");
    traceEvent("cold-reset-ok");
    return true;
}

bool Ath10kPciDevice::waitForTargetInit() {
    using namespace Ath10kCore::Reg;
    const UInt32 deadlineMs = kTargetInitTimeoutMs;
    // Linux/Ath10kMac INTx bootstrap workaround: ROM needs SOC PCIe
    // interrupt enables while FW_INDICATOR is polled.
    const UInt32 intrEnable = 0x0003a008u;
    const UInt32 intrMask = 0x0007fc00u;
    write32(intrEnable, intrMask);
    UInt32 intrReadback = 0;
    read32(intrEnable, intrReadback);
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeIntrMask", intrReadback, 32);
    }
    IOLog("Ath10kPciDevice: PCIe target IRQ mask=0x%08x\n", intrReadback);
    for (UInt32 elapsed = 0; elapsed <= deadlineMs; elapsed += kTargetInitPollMs) {
        UInt32 indicator = 0;
        if (!read32(kFwIndicator, indicator)) return false;
        if (!(indicator & kFwIndicatorInitialized)) {
            write32(intrEnable, intrMask);
        }
        if (indicator & kFwIndicatorInitialized) {
            IOLog("Ath10kPciDevice: target initialized after %u ms (0x%08x)\n",
                  elapsed, indicator);
            traceEvent("target-init-ok");
            return true;
        }
        IOSleep(kTargetInitPollMs);
    }
    UInt32 lastIndicator = 0;
    read32(kFwIndicator, lastIndicator);
    if (fPci) fPci->setProperty("Ath10kBootProbeFwIndicatorLast", lastIndicator, 32);
    IOLog("Ath10kPciDevice: target init timeout fw=0x%08x\n", lastIndicator);
    return false;
}

bool Ath10kPciDevice::readChipId(UInt32 &chipId, UInt8 &revision) {
    using namespace Ath10kCore::Reg;
    chipId = 0xffffffffu;
    revision = 0xff;
    if (!read32(chipIdOffset(), chipId)) return false;
    if (chipId == 0xffffffffu) return false;
    revision = chipRevision(chipId);
    return true;
}

// ---- M1 BMI 诊断（默认不调用）--------------------------------------------

bool Ath10kPciDevice::prepareCe7Pipes() {
    using namespace Ath10kCore::Reg;
    if (fCe7PipesReady) return true;
    if (!fPci || !fBar0) return false;

    if (!fCe7Src.allocate(2 * kCeDescriptorSize, kCeRingAlign, fMapper, DmaBuffer::Role::Ring) ||
        !fCe7Dst.allocate(2 * kCeDescriptorSize, kCeRingAlign, fMapper, DmaBuffer::Role::Ring) ||
        !fCe7Bounce.allocate(Ath10kCore::Diag::kCe7TransferLimit, kCeRingAlign,
                             fMapper, DmaBuffer::Role::Payload)) {
        return false;
    }
    zeroBytes(fCe7Src.virtualAddress(), static_cast<size_t>(fCe7Src.length()));
    zeroBytes(fCe7Dst.virtualAddress(), static_cast<size_t>(fCe7Dst.length()));
    zeroBytes(fCe7Bounce.virtualAddress(), static_cast<size_t>(fCe7Bounce.length()));
    if (!fCe7Src.syncForDevice() || !fCe7Dst.syncForDevice() ||
        !fCe7Bounce.syncForDevice()) return false;

    const uint32_t base = ceBase(7);
    uint32_t ctrl1 = 0;
    if (!read32(base + kCeCtrl1, ctrl1)) return false;
    ctrl1 &= ~(kCeCtrl1DmaxMask | kCeCtrl1SrcByteSwapMask);
    ctrl1 |= (Ath10kCore::Diag::kCe7TransferLimit & kCeCtrl1DmaxMask);
    const bool srcOk =
        write32(base + kCeSrcRingBaseLo, static_cast<uint32_t>(fCe7Src.dmaAddress())) &&
        write32(base + kCeSrcRingSize, 2) &&
        write32(base + kCeCtrl1, ctrl1) &&
        write32(base + kCeSrcWatermark, watermarkValue(0, 2));

    uint32_t ctrl1d = 0;
    if (!read32(base + kCeCtrl1, ctrl1d)) return false;
    ctrl1d &= ~kCeCtrl1DstByteSwapMask;
    const bool dstOk =
        write32(base + kCeDstRingBaseLo, static_cast<uint32_t>(fCe7Dst.dmaAddress())) &&
        write32(base + kCeDstRingSize, 2) &&
        write32(base + kCeCtrl1, ctrl1d) &&
        write32(base + kCeDstWatermark, watermarkValue(0, 2));

    uint32_t srcBase = 0, srcSize = 0, dstBase = 0, dstSize = 0;
    uint32_t sw = 0xffffffffu, sr = 0xffffffffu, dw = 0xffffffffu, dr = 0xffffffffu;
    const bool verify =
        read32(base + kCeSrcRingBaseLo, srcBase) &&
        read32(base + kCeSrcRingSize, srcSize) &&
        read32(base + kCeSrcWriteIndex, sw) &&
        read32(base + kCeCurrentSrcRead, sr) &&
        read32(base + kCeDstRingBaseLo, dstBase) &&
        read32(base + kCeDstRingSize, dstSize) &&
        read32(base + kCeDstWriteIndex, dw) &&
        read32(base + kCeCurrentDstRead, dr);

    if (fPci) {
        fPci->setProperty("Ath10kBootProbeCe7SrcDma", static_cast<uint32_t>(fCe7Src.dmaAddress()), 32);
        fPci->setProperty("Ath10kBootProbeCe7DstDma", static_cast<uint32_t>(fCe7Dst.dmaAddress()), 32);
        fPci->setProperty("Ath10kBootProbeCe7BounceDma", static_cast<uint32_t>(fCe7Bounce.dmaAddress()), 32);
    }
    if (!srcOk || !dstOk || !verify ||
        srcBase != static_cast<uint32_t>(fCe7Src.dmaAddress()) || srcSize != 2 ||
        dstBase != static_cast<uint32_t>(fCe7Dst.dmaAddress()) || dstSize != 2 ||
        sw != 0 || sr != 0 || dw != 0 || dr != 0) {
        return false;
    }
    fCe7PipesReady = true;
    traceEvent("ce7-pipes-ok");
    return true;
}

bool Ath10kPciDevice::targetCpuToCeAddress(uint32_t targetAddress, uint32_t &ceAddress) {
    using namespace Ath10kCore::Reg;
    uint32_t coreCtrl = 0;
    if (!read32(kSocCoreBase + kCoreCtrlOffset, coreCtrl) || coreCtrl == 0xffffffffu)
        return false;
    const uint32_t region = targetAddress & 0x000fffffu;
    const uint32_t window = (coreCtrl & 0x000007ffu) << 21;
    const uint32_t upper = (targetAddress >= 0x00100000u) ? 0x00100000u : 0u;
    ceAddress = window | upper | region;
    return true;
}

bool Ath10kPciDevice::ce7Transfer(bool write, uint32_t targetAddress,
                                  void *data, uint32_t nbytes) {
    using namespace Ath10kCore::Reg;
    if (!fCe7PipesReady || !fCe7Src.allocated() || !fCe7Dst.allocated() ||
        !fCe7Bounce.allocated() || !data || nbytes == 0 ||
        nbytes > Ath10kCore::Diag::kCe7TransferLimit ||
        (targetAddress & 3u) || (nbytes & 3u)) return false;

    uint32_t ceAddress = 0;
    if (!targetCpuToCeAddress(targetAddress, ceAddress)) return false;

    const uint32_t base = ceBase(7);
    uint32_t srcSlot = 0, srcRead = 0, dstSlot = 0, dstRead = 0;
    if (!read32(base + kCeSrcWriteIndex, srcSlot) ||
        !read32(base + kCeCurrentSrcRead, srcRead) ||
        !read32(base + kCeDstWriteIndex, dstSlot) ||
        !read32(base + kCeCurrentDstRead, dstRead)) return false;
    if (srcSlot >= 2 || srcRead != srcSlot || dstSlot >= 2 || dstRead != dstSlot)
        return false;

    const uint32_t srcNext = ceRingNext(srcSlot, 2);
    const uint32_t dstNext = ceRingNext(dstSlot, 2);
    auto *src = static_cast<CeDescriptor *>(fCe7Src.virtualAddress());
    auto *dst = static_cast<CeDescriptor *>(fCe7Dst.virtualAddress());
    zeroBytes(&src[srcSlot], sizeof(CeDescriptor));
    zeroBytes(&dst[dstSlot], sizeof(CeDescriptor));

    if (write) {
        copyBytes(fCe7Bounce.virtualAddress(), data, nbytes);
        dst[dstSlot].address = ceAddress;
        dst[dstSlot].nbytes = 0;
        src[srcSlot].address = static_cast<uint32_t>(fCe7Bounce.dmaAddress());
        src[srcSlot].nbytes = static_cast<uint16_t>(nbytes);
    } else {
        zeroBytes(fCe7Bounce.virtualAddress(), nbytes);
        dst[dstSlot].address = static_cast<uint32_t>(fCe7Bounce.dmaAddress());
        dst[dstSlot].nbytes = 0;
        src[srcSlot].address = ceAddress;
        src[srcSlot].nbytes = static_cast<uint16_t>(nbytes);
    }
    src[srcSlot].flags = 0;
    dst[dstSlot].flags = 0;
    OSSynchronizeIO();

    if (!fCe7Bounce.syncForDevice() || !fCe7Dst.syncForDevice() ||
        !fCe7Src.syncForDevice()) return false;

    uint32_t value = 0;
    if (!write32(base + kCeDstWriteIndex, dstNext) ||
        !read32(base + kCeDstWriteIndex, value) || value != dstNext) return false;
    if (!write32(base + kCeSrcWriteIndex, srcNext) ||
        !read32(base + kCeSrcWriteIndex, value) || value != srcNext) return false;

    bool done = false;
    uint16_t completed = 0;
    for (uint32_t waited = 0; waited <= 10000; waited += 50) {
        if (!read32(base + kCeCurrentSrcRead, srcRead)) break;
        if (!fCe7Dst.syncFromDevice()) break;
        completed = dst[dstSlot].nbytes;
        if ((srcRead & 1u) == srcNext && completed != 0) { done = true; break; }
        IODelay(50);
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeCe7Done", done);
        fPci->setProperty("Ath10kBootProbeCe7Bytes", completed, 16);
        fPci->setProperty("Ath10kBootProbeCe7Target", targetAddress, 32);
        fPci->setProperty("Ath10kBootProbeCe7Address", ceAddress, 32);
    }
    if (!done || completed != nbytes) return false;

    if (!write) {
        if (!fCe7Bounce.syncFromDevice()) return false;
        copyBytes(data, fCe7Bounce.virtualAddress(), nbytes);
    }
    src[srcSlot].nbytes = 0;
    dst[dstSlot].nbytes = 0;
    OSSynchronizeIO();
    fCe7Src.syncForDevice();
    fCe7Dst.syncForDevice();
    return true;
}

bool Ath10kPciDevice::ce7Read(uint32_t targetAddress, void *out, uint32_t nbytes) {
    return ce7Transfer(false, targetAddress, out, nbytes);
}

bool Ath10kPciDevice::ce7Write(uint32_t targetAddress, const void *data, uint32_t nbytes) {
    return ce7Transfer(true, targetAddress, const_cast<void *>(data), nbytes);
}

bool Ath10kPciDevice::runInitConfig() {
    using namespace Ath10kCore::Diag;
    uint32_t pcieState = 0;
    if (!ce7Read(kHiInterconnectAddress, &pcieState, 4) ||
        pcieState == 0 || pcieState == 0xffffffffu) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "hi-read-failed");
        return false;
    }
    uint32_t pipeCfg = 0, svcMap = 0, configFlags = 0;
    if (!ce7Read(pcieState + kPcieStatePipeCfgOffset, &pipeCfg, 4) ||
        !ce7Read(pcieState + kPcieStateServiceMapOffset, &svcMap, 4) ||
        !ce7Read(pcieState + kPcieStateConfigFlagsOffset, &configFlags, 4)) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "state-read-failed");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeInitPcieState", pcieState, 32);
        fPci->setProperty("Ath10kBootProbeInitPipeCfg", pipeCfg, 32);
        fPci->setProperty("Ath10kBootProbeInitSvcMap", svcMap, 32);
        fPci->setProperty("Ath10kBootProbeInitConfigFlags", configFlags, 32);
    }

    uint8_t verify[Ath10kCore::Diag::kCe7TransferLimit];
    if (!ce7Write(pipeCfg, kCeConfig, kCeConfigBytes) ||
        !ce7Read(pipeCfg, verify, kCeConfigBytes) ||
        memcmp(verify, kCeConfig, kCeConfigBytes) != 0) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "pipe-cfg-failed");
        return false;
    }
    if (!ce7Write(svcMap, kServiceMap, kServiceMapBytes) ||
        !ce7Read(svcMap, verify, kServiceMapBytes) ||
        memcmp(verify, kServiceMap, kServiceMapBytes) != 0) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "svc-map-failed");
        return false;
    }
    const uint32_t newFlags = configFlags & ~kPcieConfigFlagEnableL1;
    const uint32_t earlyAlloc = (kHiEarlyAllocMagic << kHiEarlyAllocMagicShift) | 9u;
    uint32_t optionFlag2 = 0;
    if (!ce7Read(kHiOptionFlag2Address, &optionFlag2, 4)) return false;
    optionFlag2 |= kHiOptionEarlyCfgDone;

    uint32_t readback = 0;
    if (!ce7Write(pcieState + kPcieStateConfigFlagsOffset, &newFlags, 4) ||
        !ce7Read(pcieState + kPcieStateConfigFlagsOffset, &readback, 4) ||
        readback != newFlags) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "config-flags-failed");
        return false;
    }
    if (!ce7Write(kHiEarlyAllocAddress, &earlyAlloc, 4) ||
        !ce7Read(kHiEarlyAllocAddress, &readback, 4) || readback != earlyAlloc) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "early-alloc-failed");
        return false;
    }
    if (!ce7Write(kHiOptionFlag2Address, &optionFlag2, 4) ||
        !ce7Read(kHiOptionFlag2Address, &readback, 4) || readback != optionFlag2) {
        if (fPci) fPci->setProperty("Ath10kBootProbeInitConfig", "option-flag2-failed");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeInitConfig", "ok");
        fPci->setProperty("Ath10kBootProbeInitConfigFlagsApplied", newFlags, 32);
        fPci->setProperty("Ath10kBootProbeInitEarlyAlloc", earlyAlloc, 32);
        fPci->setProperty("Ath10kBootProbeInitOptionFlag2", optionFlag2, 32);
    }
    traceEvent("init-config-ok");
    return true;
}

bool Ath10kPciDevice::prepareBmiPipes() {
    using namespace Ath10kCore::Reg;
    if (fBmiPipesReady) return true;
    if (!fPci || !fBar0) return false;

    fMapper = IOMapper::copyMapperForDevice(fPci);
    const uint64_t ce0Bytes = 16ull * kCeDescriptorSize;
    const uint64_t ce1Bytes = 512ull * kCeDescriptorSize;
    if (!fCe0Src.allocate(ce0Bytes, kCeRingAlign, fMapper, DmaBuffer::Role::Ring) ||
        !fCe1Dst.allocate(ce1Bytes, kCeRingAlign, fMapper, DmaBuffer::Role::Ring) ||
        !fBmiRequest.allocate(Bmi::kMaxCommandBytes, kCeRingAlign, fMapper,
                              DmaBuffer::Role::Payload) ||
        !fBmiResponse.allocate(Bmi::kMaxCommandBytes, kCeRingAlign, fMapper,
                               DmaBuffer::Role::Payload)) {
        IOLog("Ath10kPciDevice: BMI DMA allocation failed ce0=%s ce1=%s req=%s resp=%s\n",
              fCe0Src.allocationFailure(), fCe1Dst.allocationFailure(),
              fBmiRequest.allocationFailure(), fBmiResponse.allocationFailure());
        releaseBmiBuffers();
        return false;
    }

    IOLog("Ath10kPciDevice: CE rings allocated CE0(16)=0x%08x CE1(512)=0x%08x "
          "req=0x%08x resp=0x%08x mapper=%s\n",
          static_cast<UInt32>(fCe0Src.dmaAddress()),
          static_cast<UInt32>(fCe1Dst.dmaAddress()),
          static_cast<UInt32>(fBmiRequest.dmaAddress()),
          static_cast<UInt32>(fBmiResponse.dmaAddress()),
          fMapper ? "device" : "null/default");

    zeroBytes(fCe0Src.virtualAddress(), static_cast<size_t>(fCe0Src.length()));
    zeroBytes(fCe1Dst.virtualAddress(), static_cast<size_t>(fCe1Dst.length()));
    zeroBytes(fBmiResponse.virtualAddress(), static_cast<size_t>(fBmiResponse.length()));
    if (!fCe0Src.syncForDevice() || !fCe1Dst.syncForDevice() ||
        !fBmiResponse.syncForDevice()) {
        IOLog("Ath10kPciDevice: BMI ring sync failed\n");
        releaseBmiBuffers();
        return false;
    }

    const uint32_t ce0 = ceBase(0);
    UInt32 ctrl1 = 0;
    if (!read32(ce0 + kCeCtrl1, ctrl1)) {
        releaseBmiBuffers();
        return false;
    }
    ctrl1 &= ~(kCeCtrl1DmaxMask | kCeCtrl1SrcByteSwapMask);
    ctrl1 |= (kCeHostConfig[0].srcSizeMax & kCeCtrl1DmaxMask);
    const UInt32 ce0Ctrl1 = ctrl1;
    const UInt32 ce0Dma = static_cast<UInt32>(fCe0Src.dmaAddress());
    const bool ce0Ok =
        write32(ce0 + kCeSrcRingBaseLo, ce0Dma) &&
        write32(ce0 + kCeSrcRingSize, kCeHostConfig[0].srcEntries) &&
        write32(ce0 + kCeCtrl1, ctrl1) &&
        write32(ce0 + kCeSrcWatermark, watermarkValue(0, kCeHostConfig[0].srcEntries));

    const uint32_t ce1 = ceBase(1);
    ctrl1 = 0;
    if (!read32(ce1 + kCeCtrl1, ctrl1)) {
        releaseBmiBuffers();
        return false;
    }
    ctrl1 &= ~kCeCtrl1DstByteSwapMask;
    const UInt32 ce1Ctrl1 = ctrl1;
    const UInt32 ce1Dma = static_cast<UInt32>(fCe1Dst.dmaAddress());
    const bool ce1Ok =
        write32(ce1 + kCeDstRingBaseLo, ce1Dma) &&
        write32(ce1 + kCeDstRingSize, kCeHostConfig[1].dstEntries) &&
        write32(ce1 + kCeCtrl1, ctrl1) &&
        write32(ce1 + kCeDstWatermark, watermarkValue(0, kCeHostConfig[1].dstEntries));

    IOLog("Ath10kPciDevice: CE0 cfg base=0x%08x size=%u ctrl1=0x%08x wm=0x%08x ok=%u\n",
          ce0Dma, kCeHostConfig[0].srcEntries, ce0Ctrl1,
          watermarkValue(0, kCeHostConfig[0].srcEntries), ce0Ok ? 1u : 0u);
    IOLog("Ath10kPciDevice: CE1 cfg base=0x%08x size=%u ctrl1=0x%08x wm=0x%08x ok=%u\n",
          ce1Dma, kCeHostConfig[1].dstEntries, ce1Ctrl1,
          watermarkValue(0, kCeHostConfig[1].dstEntries), ce1Ok ? 1u : 0u);

    UInt32 srcBase = 0, srcSize = 0, dstBase = 0, dstSize = 0;
    UInt32 srcWrite = 0xffffffffu, srcRead = 0xffffffffu;
    UInt32 dstWrite = 0xffffffffu, dstRead = 0xffffffffu;
    const bool verify =
        read32(ce0 + kCeSrcRingBaseLo, srcBase) &&
        read32(ce0 + kCeSrcRingSize, srcSize) &&
        read32(ce0 + kCeSrcWriteIndex, srcWrite) &&
        read32(ce0 + kCeCurrentSrcRead, srcRead) &&
        read32(ce1 + kCeDstRingBaseLo, dstBase) &&
        read32(ce1 + kCeDstRingSize, dstSize) &&
        read32(ce1 + kCeDstWriteIndex, dstWrite) &&
        read32(ce1 + kCeCurrentDstRead, dstRead);

    IOLog("Ath10kPciDevice: BMI pipes CE0 base=%08x size=%u idx=%u/%u "
          "CE1 base=%08x size=%u idx=%u/%u\n",
          srcBase, srcSize, srcWrite, srcRead, dstBase, dstSize, dstWrite, dstRead);

    if (!ce0Ok || !ce1Ok || !verify || srcBase != ce0Dma || srcSize != 16 ||
        dstBase != ce1Dma || dstSize != 512 || srcWrite != 0 || srcRead != 0 ||
        dstWrite != 0 || dstRead != 0) {
        IOLog("Ath10kPciDevice: BMI pipe verification failed\n");
        releaseBmiBuffers();
        return false;
    }
    fBmiPipesReady = true;
    traceEvent("bmi-pipes-ok");
    return true;
}

bool Ath10kPciDevice::wakeTargetCpuForBmi() {
    using namespace Ath10kCore::Reg;
    const UInt32 address = kSocCoreBase + kCoreCtrlOffset;
    UInt32 before = 0, after = 0;
    if (!read32(address, before)) return false;
    const UInt32 written = before | kCoreCtrlCpuIntrMask;
    if (!write32(address, written)) return false;
    OSSynchronizeIO();
    IODelay(100);
    read32(address, after);
    setProperty("Ath10kBootProbeCoreCtrlBefore", before, 32);
    setProperty("Ath10kBootProbeCoreCtrlAfter", after, 32);
    IOLog("Ath10kPciDevice: CORE_CTRL 0x%08x -> 0x%08x (readback 0x%08x)\n",
          before, written, after);
    traceEvent("wake-cpu-ok");
    return true;
}

bool Ath10kPciDevice::bmiExchange(const uint8_t *request, uint32_t requestLength,
                                  uint8_t *response, uint32_t &responseLength) {
    using namespace Ath10kCore::Reg;
    setProperty("Ath10kBootProbeBmiExchangeSelf", true);
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeBmiStage", "exchange-enter");
        fPci->setProperty("Ath10kBootProbeBmiStage", "validation");
        fPci->setProperty("Ath10kBootProbeBmiPipesReady", fBmiPipesReady);
        fPci->setProperty("Ath10kBootProbeBmiReqAllocated", fBmiRequest.allocated());
        fPci->setProperty("Ath10kBootProbeBmiRespAllocated", fBmiResponse.allocated());
        fPci->setProperty("Ath10kBootProbeBmiRequestLength", requestLength, 32);
        fPci->setProperty("Ath10kBootProbeBmiResponseCapacity", responseLength, 32);
    }
    if (!fBmiPipesReady || !fBmiRequest.allocated() || !fBmiResponse.allocated() ||
        !request || !requestLength || requestLength > Bmi::kMaxCommandBytes ||
        !response || !responseLength || responseLength > Bmi::kMaxCommandBytes) {
        if (fPci) fPci->setProperty("Ath10kBootProbeBmiStage", "invalid-arg");
        IOLog("Ath10kPciDevice: BMI exchange invalid arg req=%u resp-cap=%u\n",
              requestLength, responseLength);
        return false;
    }

    // CE 索引是滚动所有权，不是每次从 0 开始。先确认两条 ring 都空闲，
    // 再使用当前 write slot，并在 doorbell 中推进到 next slot。
    if (fPci) fPci->setProperty("Ath10kBootProbeBmiStage", "enter");
    UInt32 srcSlot = 0xffffffffu, dstSlot = 0xffffffffu;
    UInt32 srcReadBefore = 0xffffffffu, dstReadBefore = 0xffffffffu;
    if (!read32(ceBase(0) + kCeSrcWriteIndex, srcSlot) ||
        !read32(ceBase(0) + kCeCurrentSrcRead, srcReadBefore) ||
        !read32(ceBase(1) + kCeDstWriteIndex, dstSlot) ||
        !read32(ceBase(1) + kCeCurrentDstRead, dstReadBefore)) {
        IOLog("Ath10kPciDevice: BMI ring index read failed\n");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeBmiSrcSlot", srcSlot, 32);
        fPci->setProperty("Ath10kBootProbeBmiSrcReadBefore", srcReadBefore, 32);
        fPci->setProperty("Ath10kBootProbeBmiDstSlot", dstSlot, 32);
        fPci->setProperty("Ath10kBootProbeBmiDstReadBefore", dstReadBefore, 32);
    }
    if (srcSlot >= kCeHostConfig[0].srcEntries || srcReadBefore != srcSlot ||
        dstSlot >= kCeHostConfig[1].dstEntries || dstReadBefore != dstSlot) {
        if (fPci) fPci->setProperty("Ath10kBootProbeBmiStage", "rings-not-idle");
        IOLog("Ath10kPciDevice: BMI rings not idle src=%u/%u dst=%u/%u\n",
              srcSlot, srcReadBefore, dstSlot, dstReadBefore);
        return false;
    }
    const UInt32 srcNext = ceRingNext(srcSlot, kCeHostConfig[0].srcEntries);
    const UInt32 dstNext = ceRingNext(dstSlot, kCeHostConfig[1].dstEntries);

    auto *requestBuffer = static_cast<uint8_t *>(fBmiRequest.virtualAddress());
    zeroBytes(requestBuffer, Bmi::kMaxCommandBytes);
    copyBytes(requestBuffer, request, requestLength);
    if (!fBmiRequest.syncForDevice()) {
        IOLog("Ath10kPciDevice: BMI request sync failed\n");
        return false;
    }

    auto *src = static_cast<CeDescriptor *>(fCe0Src.virtualAddress());
    auto *dst = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    zeroBytes(&src[srcSlot], sizeof(CeDescriptor));
    zeroBytes(&dst[dstSlot], sizeof(CeDescriptor));
    dst[dstSlot].address = static_cast<uint32_t>(fBmiResponse.dmaAddress());
    dst[dstSlot].nbytes = 0;
    dst[dstSlot].flags = 0;
    src[srcSlot].address = static_cast<uint32_t>(fBmiRequest.dmaAddress());
    src[srcSlot].nbytes = static_cast<uint16_t>(requestLength);
    src[srcSlot].flags = kCeDescriptorFlagsAnonymous;

    if (!fCe1Dst.syncForDevice() || !fCe0Src.syncForDevice()) {
        IOLog("Ath10kPciDevice: BMI descriptor sync failed\n");
        return false;
    }
    const UInt32 command = readLe32(request);
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeBmiCmd", command, 32);
        fPci->setProperty("Ath10kBootProbeCe0Dma", static_cast<UInt32>(fCe0Src.dmaAddress()), 32);
        fPci->setProperty("Ath10kBootProbeCe1Dma", static_cast<UInt32>(fCe1Dst.dmaAddress()), 32);
        fPci->setProperty("Ath10kBootProbeBmiReqDma", static_cast<UInt32>(fBmiRequest.dmaAddress()), 32);
        fPci->setProperty("Ath10kBootProbeBmiRespDma", static_cast<UInt32>(fBmiResponse.dmaAddress()), 32);
    }
    IOLog("Ath10kPciDevice: BMI cmd=0x%08x bytes=%u slots tx=%u->%u rx=%u->%u "
          "CE0-TX desc addr=0x%08x nbytes=%u flags=0x%04x "
          "CE1-RX desc addr=0x%08x nbytes=0\n",
          command, requestLength, srcSlot, srcNext, dstSlot, dstNext,
          src[srcSlot].address, src[srcSlot].nbytes, src[srcSlot].flags,
          dst[dstSlot].address);

    UInt32 value = 0;
    if (!write32(ceBase(1) + kCeDstWriteIndex, dstNext) ||
        !read32(ceBase(1) + kCeDstWriteIndex, value) || value != dstNext) {
        IOLog("Ath10kPciDevice: CE1 dst doorbell failed slot=%u next=%u read=%u\n",
              dstSlot, dstNext, value);
        return false;
    }
    IOLog("Ath10kPciDevice: CE1 RX posted, dst-write-index=%u\n", dstNext);

    if (!write32(ceBase(0) + kCeSrcWriteIndex, srcNext) ||
        !read32(ceBase(0) + kCeSrcWriteIndex, value) || value != srcNext) {
        IOLog("Ath10kPciDevice: CE0 src doorbell failed slot=%u next=%u read=%u\n",
              srcSlot, srcNext, value);
        return false;
    }
    IOLog("Ath10kPciDevice: CE0 TX submitted, src-write-index=%u\n", srcNext);

    const uint32_t timeoutMs = 3000;
    uint32_t srcRead = 0xffffffffu;
    uint16_t responseBytes = 0;
    bool txDone = false;
    bool rxDone = false;
    for (uint32_t elapsed = 0; elapsed <= timeoutMs; elapsed += 1) {
        if (!read32(ceBase(0) + kCeCurrentSrcRead, srcRead)) break;
        txDone = (srcRead == srcNext);
        if (!fCe1Dst.syncFromDevice()) break;
        responseBytes = dst[dstSlot].nbytes;
        rxDone = responseBytes != 0 && responseBytes <= responseLength;
        if (txDone && rxDone) break;
        if ((elapsed % 250u) == 0u) {
            IOLog("Ath10kPciDevice: BMI poll %u ms tx-src-read=%u/%u rx-bytes=%u\n",
                  elapsed, srcRead, srcNext, responseBytes);
        }
        IOSleep(1);
    }

    IOLog("Ath10kPciDevice: BMI wait cmd=0x%08x tx=%u rx=%u bytes=%u\n",
          command, txDone ? 1u : 0u, rxDone ? 1u : 0u, responseBytes);
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeBmiTxDone", txDone);
        fPci->setProperty("Ath10kBootProbeBmiRxBytes", responseBytes, 16);
        fPci->setProperty("Ath10kBootProbeBmiSrcRead", srcRead, 32);
        fPci->setProperty("Ath10kBootProbeBmiStage", (txDone && rxDone) ? "done" : "timeout");
    }
    if (!txDone || !rxDone) {
        fDmaQuarantine = true;
        return false;
    }
    if (!fBmiResponse.syncFromDevice()) {
        fDmaQuarantine = true;
        return false;
    }

    copyBytes(response, fBmiResponse.virtualAddress(), responseBytes);
    responseLength = responseBytes;

    dst[dstSlot].nbytes = 0;
    src[srcSlot].nbytes = 0;
    OSSynchronizeIO();
    if (!fCe1Dst.syncForDevice() || !fCe0Src.syncForDevice()) {
        fDmaQuarantine = true;
        return false;
    }
    return true;
}

bool Ath10kPciDevice::bmiGetTargetInfo() {
    setProperty("Ath10kBootProbeBmiGetTargetInfoSelf", true);
    setProperty("Ath10kBootProbeBmiPciPtr", static_cast<UInt64>(reinterpret_cast<uintptr_t>(fPci)), 64);
    if (fPci) fPci->setProperty("Ath10kBootProbeBmiGetTargetInfo", "entered");
    uint8_t request[4];
    uint8_t response[Bmi::kMaxCommandBytes];
    const uint32_t requestLength = Bmi::buildGetTargetInfo(request, sizeof(request));
    uint32_t responseLength = sizeof(response);
    if (fPci) fPci->setProperty("Ath10kBootProbeBmiGetRequestLength", requestLength, 32);
    if (requestLength != 4 ||
        !bmiExchange(request, requestLength, response, responseLength)) {
        return false;
    }

    const auto parsed = Bmi::parseGetTargetInfo(response, responseLength);
    if (!parsed.valid) {
        IOLog("Ath10kPciDevice: GET_TARGET_INFO parse failed: %s\n", parsed.error);
        fDmaQuarantine = true;
        return false;
    }

    setProperty("Ath10kBootProbeTargetVersion", parsed.info.version, 32);
    setProperty("Ath10kBootProbeTargetType", parsed.info.type, 32);
    setProperty("Ath10kBootProbeTargetLength", parsed.info.length, 32);
    IOLog("Ath10kPciDevice: BMI GET_TARGET_INFO OK version=0x%08x type=%u len=%u "
          "resp-bytes=%u\n",
          parsed.info.version, parsed.info.type, parsed.info.length, responseLength);
    traceEvent("bmi-ok");
    return true;
}

bool Ath10kPciDevice::bmiSendOnly(const uint8_t *request, uint32_t requestLength) {
    using namespace Ath10kCore::Reg;
    if (!fBmiPipesReady || !fBmiRequest.allocated() || !request ||
        !requestLength || requestLength > Bmi::kMaxCommandBytes) {
        return false;
    }

    UInt32 srcSlot = 0xffffffffu, srcRead = 0xffffffffu;
    if (!read32(ceBase(0) + kCeSrcWriteIndex, srcSlot) ||
        !read32(ceBase(0) + kCeCurrentSrcRead, srcRead) ||
        srcSlot >= kCeHostConfig[0].srcEntries || srcRead != srcSlot) {
        IOLog("Ath10kPciDevice: BMI send-only ring not idle src=%u/%u\n",
              srcSlot, srcRead);
        return false;
    }
    const UInt32 srcNext = ceRingNext(srcSlot, kCeHostConfig[0].srcEntries);

    auto *buffer = static_cast<uint8_t *>(fBmiRequest.virtualAddress());
    zeroBytes(buffer, Bmi::kMaxCommandBytes);
    copyBytes(buffer, request, requestLength);
    if (!fBmiRequest.syncForDevice()) return false;

    auto *src = static_cast<CeDescriptor *>(fCe0Src.virtualAddress());
    zeroBytes(&src[srcSlot], sizeof(CeDescriptor));
    src[srcSlot].address = static_cast<uint32_t>(fBmiRequest.dmaAddress());
    src[srcSlot].nbytes = static_cast<uint16_t>(requestLength);
    src[srcSlot].flags = kCeDescriptorFlagsAnonymous;
    if (!fCe0Src.syncForDevice()) return false;

    const UInt32 command = readLe32(request);
    IOLog("Ath10kPciDevice: BMI send-only cmd=0x%08x bytes=%u slot=%u->%u\n",
          command, requestLength, srcSlot, srcNext);

    UInt32 value = 0;
    if (!write32(ceBase(0) + kCeSrcWriteIndex, srcNext) ||
        !read32(ceBase(0) + kCeSrcWriteIndex, value) || value != srcNext) {
        IOLog("Ath10kPciDevice: BMI send-only doorbell failed\n");
        return false;
    }

    bool done = false;
    for (uint32_t elapsed = 0; elapsed <= 3000; ++elapsed) {
        if (!read32(ceBase(0) + kCeCurrentSrcRead, srcRead)) break;
        if (srcRead == srcNext) {
            done = true;
            break;
        }
        IOSleep(1);
    }
    if (!done) {
        IOLog("Ath10kPciDevice: BMI send-only timeout src=%u/%u\n", srcRead, srcNext);
        fDmaQuarantine = true;
        return false;
    }

    src[srcSlot].nbytes = 0;
    OSSynchronizeIO();
    if (!fCe0Src.syncForDevice()) {
        fDmaQuarantine = true;
        return false;
    }
    return true;
}

bool Ath10kPciDevice::bmiReadMemory(uint32_t address, uint8_t *out, uint32_t length) {
    if (!out || !length || (address & 3u) || (length & 3u))
        return false;
    uint8_t request[Bmi::kMaxCommandBytes];
    uint8_t response[Bmi::kMaxCommandBytes];
    uint32_t done = 0;
    while (done < length) {
        const uint32_t left = length - done;
        const uint32_t chunk = left < sizeof(response) ? left : sizeof(response);
        const uint32_t requestLength =
            Bmi::buildReadMemory(request, sizeof(request), address + done, chunk);
        if (!requestLength) return false;
        uint32_t responseLength = sizeof(response);
        if (!bmiExchange(request, requestLength, response, responseLength) ||
            responseLength < chunk) {
            return false;
        }
        copyBytes(out + done, response, chunk);
        IOLog("Ath10kPciDevice: BMI READ addr=0x%08x bytes=%u ok\n",
              address + done, chunk);
        done += chunk;
    }
    return true;
}

bool Ath10kPciDevice::bmiUploadBoard() {
#if ATH10K_BOOTPROBE_UPLOAD
    FirmwareProfile profile{};
    if (!ath10kBuildPayloadProfile(profile)) {
        IOLog("Ath10kPciDevice: payload profile invalid\n");
        return false;
    }
    if (!profileMatchesIdentity(profile, kDeviceQca9377,
                                kSubsystemVendorSamsung, kSubsystemDeviceSamsung,
                                kQca9377Hw11Rev)) {
        IOLog("Ath10kPciDevice: payload identity mismatch\n");
        return false;
    }

    uint8_t hostInterest[8];
    if (!bmiReadMemory(kHostInterestBoardDataAddress, hostInterest,
                       sizeof(hostInterest))) {
        return false;
    }
    const uint32_t boardAddress = readLe32(hostInterest);
    const bool initialized = readLe32(hostInterest + 4) != 0;
    IOLog("Ath10kPciDevice: board upload target=0x%08x initialized=%u\n",
          boardAddress, initialized ? 1u : 0u);
    if (initialized) {
        IOLog("Ath10kPciDevice: board already initialized, skipping\n");
        return true;
    }
    if (!boardAddressValid(profile, boardAddress)) {
        IOLog("Ath10kPciDevice: board address invalid for profile\n");
        return false;
    }

    uint8_t ext[12];
    if (bmiReadMemory(kHostInterestBoardExtDataAddress, ext, 4) &&
        bmiReadMemory(kHostInterestBoardExtConfigAddress, ext + 4, 4) &&
        bmiReadMemory(kHostInterestCalDataAddress, ext + 8, 4)) {
        const uint32_t extData = readLe32(ext);
        const uint32_t extConfig = readLe32(ext + 4);
        const uint32_t calData = readLe32(ext + 8);
        IOLog("Ath10kPciDevice: board ext data=0x%08x config=0x%08x cal=0x%08x\n",
              extData, extConfig, calData);
        if (extData || extConfig || calData) {
            IOLog("Ath10kPciDevice: board prerequisite layout not empty\n");
            return false;
        }
    } else {
        IOLog("Ath10kPciDevice: board prerequisite read failed\n");
        return false;
    }

    PciBmiTransport transport(*this);
    BmiBoot boot(transport, profile);
    if (!boot.configureBootHostInterest(profile.device)) {
        IOLog("Ath10kPciDevice: boot host-interest config failed: %s\n",
              boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    IOLog("Ath10kPciDevice: boot host-interest configured\n");
    if (!boot.uploadBoard(boardAddress)) {
        IOLog("Ath10kPciDevice: board upload failed: %s\n", boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    IOLog("Ath10kPciDevice: board upload OK bytes=%u\n", profile.boardSize);
    return true;
#else
    return false;
#endif
}

bool Ath10kPciDevice::bmiUploadOtp() {
#if ATH10K_BOOTPROBE_OTP
    FirmwareProfile profile{};
    if (!ath10kBuildPayloadProfile(profile)) {
        IOLog("Ath10kPciDevice: OTP payload profile invalid\n");
        return false;
    }

    uint8_t hostInterest[8];
    if (!bmiReadMemory(kHostInterestBoardDataAddress, hostInterest,
                       sizeof(hostInterest)) ||
        readLe32(hostInterest + 4) == 0) {
        IOLog("Ath10kPciDevice: OTP requires initialized board\n");
        return false;
    }

    PciBmiTransport transport(*this);
    BmiBoot boot(transport, profile);
    IOLog("Ath10kPciDevice: OTP upload begin bytes=%u\n", profile.otpSize);
    if (!boot.uploadOtp()) {
        IOLog("Ath10kPciDevice: OTP upload failed: %s\n", boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    IOLog("Ath10kPciDevice: OTP upload OK\n");
    return true;
#else
    return false;
#endif
}

bool Ath10kPciDevice::bmiDone() {
    uint8_t command[4];
    if (Bmi::buildDone(command, sizeof(command)) != 4) return false;
    if (!bmiSendOnly(command, sizeof(command))) return false;
    setProperty("Ath10kBootProbeBmiDoneOk", true);
    return true;
}

bool Ath10kPciDevice::htcArmReady() {
    using namespace Ath10kCore::Reg;
    if (!fHtcReady.allocated()) {
        if (!fHtcReady.allocate(2048, kCeRingAlign, fMapper, DmaBuffer::Role::Payload)) {
            if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "alloc-failed");
            return false;
        }
    }
    zeroBytes(fHtcReady.virtualAddress(), static_cast<size_t>(fHtcReady.length()));
    if (!fHtcReady.syncForDevice()) return false;

    uint32_t fwIndicator = 0;
    if (!read32(kFwIndicator, fwIndicator) || fwIndicator == 0xffffffffu ||
        (fwIndicator & kFwIndicatorEventPending)) {
        if (fPci) {
            fPci->setProperty("Ath10kBootProbeHtcFwIndicator", fwIndicator, 32);
            fPci->setProperty("Ath10kBootProbeHtcReadyError", "firmware-not-ready");
        }
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kBootProbeHtcFwIndicator", fwIndicator, 32);

    const uint32_t base = ceBase(1);
    // Ath10kMac prepareHTCReadyReceive requires CE1 src_sz_max == 2048.
    uint32_t ce1Ctrl1 = 0;
    if (!read32(base + kCeCtrl1, ce1Ctrl1)) return false;
    ce1Ctrl1 &= ~kCeCtrl1DmaxMask;
    ce1Ctrl1 |= (2048u & kCeCtrl1DmaxMask);
    if (!write32(base + kCeCtrl1, ce1Ctrl1)) return false;
    uint32_t ce1Ctrl1Read = 0;
    if (!read32(base + kCeCtrl1, ce1Ctrl1Read) ||
        (ce1Ctrl1Read & kCeCtrl1DmaxMask) != 2048u) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "ce1-dmax");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kBootProbeHtcCe1Ctrl1", ce1Ctrl1Read, 32);

    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeDstWriteIndex, slot) ||
        !read32(base + kCeCurrentDstRead, read)) return false;
    if (slot >= kCeHostConfig[1].dstEntries || read != slot) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "ring-not-idle");
        return false;
    }
    const uint32_t next = ceRingNext(slot, kCeHostConfig[1].dstEntries);
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fHtcReady.dmaAddress());
    ring[slot].nbytes = 0;
    ring[slot].flags = 0;
    if (!fCe1Dst.syncForDevice()) return false;
    uint32_t value = 0;
    if (!write32(base + kCeDstWriteIndex, next) ||
        !read32(base + kCeDstWriteIndex, value) || value != next) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "post-failed");
        return false;
    }
    fHtcSlot = slot;
    fHtcArmed = true;
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcArmSlot", slot, 32);
        fPci->setProperty("Ath10kBootProbeHtcArmNext", next, 32);
        fPci->setProperty("Ath10kBootProbeHtcArm", "ok");
    }
    return true;
}

bool Ath10kPciDevice::htcWaitReady() {
    using namespace Ath10kCore::Htc;
    using namespace Ath10kCore::Reg;
    if (!fHtcArmed || !fHtcReady.allocated() || !fCe1Dst.allocated())
        return false;
    const uint32_t slot = fHtcSlot;
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());

    uint16_t bytes = 0;
    bool done = false;
    uint32_t fwIndicator = 0;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(kFwIndicator, fwIndicator) || fwIndicator == 0xffffffffu) break;
        if (fwIndicator & kFwIndicatorEventPending) {
            if (fPci) fPci->setProperty("Ath10kBootProbeHtcFwIndicator", fwIndicator, 32);
            if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "firmware-crash");
            return false;
        }
        if (!fCe1Dst.syncFromDevice()) break;
        bytes = ring[slot].nbytes;
        if (bytes != 0) { done = true; break; }
        IOSleep(10);
    }
    if (fPci) fPci->setProperty("Ath10kBootProbeHtcFwIndicator", fwIndicator, 32);
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcReadyDone", done);
        fPci->setProperty("Ath10kBootProbeHtcReadyBytes", bytes, 16);
    }
    if (!done || bytes < 8 || bytes > 2048) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", "timeout");
        return false;
    }
    if (!fHtcReady.syncFromDevice()) return false;
    ReadyInfo info{};
    const char *error = parseReady(static_cast<const uint8_t *>(fHtcReady.virtualAddress()), bytes, info);
    if (error) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcReadyError", error);
        return false;
    }
    fHtcCredits = info.credits;
    fHtcCreditSize = info.creditSize;
    fHtcMaxEndpoints = info.maxEndpoints;
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcReadyOk", true);
        fPci->setProperty("Ath10kBootProbeHtcCredits", info.credits, 16);
        fPci->setProperty("Ath10kBootProbeHtcCreditSize", info.creditSize, 16);
        fPci->setProperty("Ath10kBootProbeHtcMaxEndpoints", info.maxEndpoints, 8);
        fPci->setProperty("Ath10kBootProbeHtcVersion", info.version, 8);
        fPci->setProperty("Ath10kBootProbeHtcPayloadBytes", info.payloadBytes, 16);
    }
    ring[slot].nbytes = 0;
    OSSynchronizeIO();
    fCe1Dst.syncForDevice();
    return true;
}

bool Ath10kPciDevice::htcControlExchange(const uint8_t *request,
                                         uint32_t requestBytes,
                                         bool expectResponse,
                                         uint8_t *response,
                                         uint32_t &responseBytes) {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!request || requestBytes < kHeaderBytes || requestBytes > kControlMaxBytes ||
        (expectResponse && (!response || responseBytes == 0 ||
                            responseBytes > kControlMaxBytes)))
        return false;
    const uint32_t capacity = responseBytes;
    responseBytes = 0;
    if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "enter");
    if (!fCe1Dst.allocated() || !fCe0Src.allocated()) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "rings-missing");
        return false;
    }

    if (!fHtcControl.allocated() &&
        !fHtcControl.allocate(kControlMaxBytes, kCeRingAlign, fMapper, DmaBuffer::Role::Payload))
        return false;
    if (expectResponse && !fHtcRx.allocated() &&
        !fHtcRx.allocate(2048, kCeRingAlign, fMapper, DmaBuffer::Role::Payload))
        return false;

    uint32_t rxSlot = 0, rxRead = 0, rxNext = 0;
    if (expectResponse) {
        const uint32_t base = ceBase(1);
        if (!read32(base + kCeDstWriteIndex, rxSlot) ||
            !read32(base + kCeCurrentDstRead, rxRead)) return false;
        if (rxSlot >= kCeHostConfig[1].dstEntries || rxRead != rxSlot) return false;
        rxNext = ceRingNext(rxSlot, kCeHostConfig[1].dstEntries);
        zeroBytes(fHtcRx.virtualAddress(), static_cast<size_t>(fHtcRx.length()));
        if (!fHtcRx.syncForDevice()) return false;
        auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
        zeroBytes(&ring[rxSlot], sizeof(CeDescriptor));
        ring[rxSlot].address = static_cast<uint32_t>(fHtcRx.dmaAddress());
        ring[rxSlot].nbytes = 0;
        ring[rxSlot].flags = 0;
        if (!fCe1Dst.syncForDevice()) return false;
        uint32_t value = 0;
        if (!write32(base + kCeDstWriteIndex, rxNext) ||
            !read32(base + kCeDstWriteIndex, value) || value != rxNext)
            return false;
    }

    zeroBytes(fHtcControl.virtualAddress(), static_cast<size_t>(fHtcControl.length()));
    copyBytes(fHtcControl.virtualAddress(), request, requestBytes);
    static_cast<uint8_t *>(fHtcControl.virtualAddress())[5] = fHtcTxSeq++;
    if (!fHtcControl.syncForDevice()) return false;

    const uint32_t txBase = ceBase(0);
    uint32_t txSlot = 0, txRead = 0;
    if (!read32(txBase + kCeSrcWriteIndex, txSlot) ||
        !read32(txBase + kCeCurrentSrcRead, txRead)) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "index-read-failed");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagHtcTxSlot", txSlot, 32);
        fPci->setProperty("Ath10kDiagHtcTxRead", txRead, 32);
    }
    if (txSlot >= kCeHostConfig[0].srcEntries || txRead != txSlot) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "ring-not-idle");
        return false;
    }
    const uint32_t txNext = ceRingNext(txSlot, kCeHostConfig[0].srcEntries);
    auto *txRing = static_cast<CeDescriptor *>(fCe0Src.virtualAddress());
    zeroBytes(&txRing[txSlot], sizeof(CeDescriptor));
    txRing[txSlot].address = static_cast<uint32_t>(fHtcControl.dmaAddress());
    txRing[txSlot].nbytes = static_cast<uint16_t>(requestBytes);
    txRing[txSlot].flags = 0;
    if (!fCe0Src.syncForDevice()) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "descriptor-sync-failed");
        return false;
    }
    uint32_t value = 0;
    if (!write32(txBase + kCeSrcWriteIndex, txNext) ||
        !read32(txBase + kCeSrcWriteIndex, value) || value != txNext) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "doorbell-failed");
        return false;
    }

    bool txDone = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(txBase + kCeCurrentSrcRead, txRead)) break;
        if (txRead == txNext) { txDone = true; break; }
        IOSleep(10);
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagHtcTxNext", txNext, 32);
        fPci->setProperty("Ath10kDiagHtcTxLastRead", txRead, 32);
    }
    if (!txDone) {
        if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "tx-timeout");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagHtcTxStage", "tx-ok");

    if (!expectResponse) return true;

    auto *rxRing = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    uint16_t bytes = 0;
    bool rxDone = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!fCe1Dst.syncFromDevice()) break;
        bytes = rxRing[rxSlot].nbytes;
        if (bytes != 0) { rxDone = true; break; }
        IOSleep(10);
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcControlRxBytes", bytes, 16);
        fPci->setProperty("Ath10kBootProbeHtcControlRxDone", rxDone);
    }
    if (!rxDone || bytes > capacity) return false;
    if (!fHtcRx.syncFromDevice()) return false;
    copyBytes(response, fHtcRx.virtualAddress(), bytes);
    responseBytes = bytes;
    rxRing[rxSlot].nbytes = 0;
    OSSynchronizeIO();
    fCe1Dst.syncForDevice();
    return true;
}

bool Ath10kPciDevice::htcConnectServices() {
    using namespace Ath10kCore::Htc;
    if (fHtcMaxEndpoints == 0 || fHtcCredits == 0 || fHtcCreditSize == 0)
        return false;

    uint8_t frame[kControlMaxBytes];
    uint8_t response[kControlMaxBytes];
    uint32_t responseBytes = sizeof(response);

    const uint32_t httLength = buildConnectService(frame, sizeof(frame),
                                                   0x0300, kConnectFlagDisableCreditFlow);
    if (!httLength || !htcControlExchange(frame, httLength, true, response, responseBytes))
        return false;
    ServiceInfo htt{};
    const char *httError = parseConnectServiceResponse(response, responseBytes, 0x0300,
                                                       fHtcMaxEndpoints, htt);
    if (httError) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcHttError", httError);
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcHttEndpoint", htt.endpoint, 8);
        fPci->setProperty("Ath10kBootProbeHtcHttMax", htt.maxMessageSize, 16);
    }

    responseBytes = sizeof(response);
    const uint16_t wmiFlags = static_cast<uint16_t>(fHtcCredits << 8);
    const uint32_t wmiLength = buildConnectService(frame, sizeof(frame), 0x0100, wmiFlags);
    if (!wmiLength || !htcControlExchange(frame, wmiLength, true, response, responseBytes))
        return false;
    ServiceInfo wmi{};
    const char *wmiError = parseConnectServiceResponse(response, responseBytes, 0x0100,
                                                       fHtcMaxEndpoints, wmi);
    if (wmiError) {
        if (fPci) fPci->setProperty("Ath10kBootProbeHtcWmiError", wmiError);
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeHtcWmiEndpoint", wmi.endpoint, 8);
        fPci->setProperty("Ath10kBootProbeHtcWmiMax", wmi.maxMessageSize, 16);
    }

    if (fPci) fPci->setProperty("Ath10kBootProbeHtcServicesConnected", true);
    traceEvent("htc-services-connected");
    return true;
}

bool Ath10kPciDevice::prepareWmiRx() {
    using namespace Ath10kCore::Reg;
    if (!fWmiRing.allocated() &&
        !fWmiRing.allocate(128 * kCeDescriptorSize, kCeRingAlign, fMapper, DmaBuffer::Role::Ring)) {
        if (fPci) fPci->setProperty("Ath10kDiagEchoStage", "ce2-ring-alloc");
        return false;
    }
    if (!fWmiRx.allocated() &&
        !fWmiRx.allocate(4096, kCeRingAlign, fMapper, DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagEchoStage", "ce2-buffer-alloc");
        return false;
    }
    zeroBytes(fWmiRing.virtualAddress(), static_cast<size_t>(fWmiRing.length()));
    zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
    if (!fWmiRing.syncForDevice() || !fWmiRx.syncForDevice()) return false;

    const uint32_t base = ceBase(2);
    uint32_t ctrl1 = 0;
    if (!read32(base + kCeCtrl1, ctrl1)) return false;
    ctrl1 &= ~kCeCtrl1DstByteSwapMask;
    if (!write32(base + kCeDstRingBaseLo, static_cast<uint32_t>(fWmiRing.dmaAddress())) ||
        !write32(base + kCeDstRingSize, 128) ||
        !write32(base + kCeCtrl1, ctrl1) ||
        !write32(base + kCeDstWatermark, watermarkValue(0, 128)))
        return false;
    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeDstWriteIndex, slot) ||
        !read32(base + kCeCurrentDstRead, read)) return false;
    if (slot >= 128) {
        if (fPci) {
            fPci->setProperty("Ath10kDiagEchoStage", "ce2-ring-not-idle");
            fPci->setProperty("Ath10kDiagEchoCe2Write", slot, 32);
            fPci->setProperty("Ath10kDiagEchoCe2Read", read, 32);
        }
        return false;
    }
    fWmiSlot = slot;
    const uint32_t next = ceRingNext(slot, 128);
    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fWmiRx.dmaAddress());
    ring[slot].nbytes = 0;
    ring[slot].flags = 0;
    if (!fWmiRing.syncForDevice()) return false;
    uint32_t value = 0;
    if (!write32(base + kCeDstWriteIndex, next) ||
        !read32(base + kCeDstWriteIndex, value) || value != next) {
        if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "ce2-post-failed");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeWmiArmSlot", slot, 32);
        fPci->setProperty("Ath10kBootProbeWmiArmNext", next, 32);
    }
    return true;
}

bool Ath10kPciDevice::wmiBootstrap() {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!prepareWmiRx()) return false;

    uint8_t setup[kSetupCompleteExFrameBytes];
    const uint32_t setupLength = buildSetupCompleteEx(setup, sizeof(setup), 0);
    uint32_t unused = 0;
    if (!setupLength || !htcControlExchange(setup, setupLength, false, nullptr, unused))
        return false;
    if (fPci) fPci->setProperty("Ath10kBootProbeHtcSetupComplete", true);
    traceEvent("htc-setup-complete");

    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    uint8_t frame[4096];
    uint16_t bytes = 0;
    bool ready = false;
    uint32_t fwIndicator = 0;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(kFwIndicator, fwIndicator) || fwIndicator == 0xffffffffu) break;
        if (fwIndicator & kFwIndicatorEventPending) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiFwIndicator", fwIndicator, 32);
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "firmware-crash");
            return false;
        }
        if (!fWmiRing.syncFromDevice()) break;
        bytes = ring[fWmiSlot].nbytes;
        if (bytes == 0) { IOSleep(10); continue; }
        if (bytes > sizeof(frame)) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "oversize");
            return false;
        }
        if (!fWmiRx.syncFromDevice()) break;
        parseWmiCredits(static_cast<const uint8_t *>(fWmiRx.virtualAddress()), bytes);
        copyBytes(frame, fWmiRx.virtualAddress(), bytes);
        Header header{};
        if (!parseHeader(frame, bytes, header)) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "bad-htc-frame");
            return false;
        }
        if (header.endpoint != 2) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "unexpected-endpoint");
            return false;
        }
        const uint32_t body = header.payloadLength - header.trailerLength;
        if (body < 4) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "short-wmi");
            return false;
        }
        const uint32_t eventId =
            Ath10kCore::Wmi::read32(frame + kHeaderBytes) & 0x00ffffffu;
        if (fPci) {
            fPci->setProperty("Ath10kBootProbeWmiLastEventId", eventId, 32);
            fPci->setProperty("Ath10kBootProbeWmiEventCount", fFwEventCount + 1u, 32);
        }
        if (eventId != 0x000001u && eventId != 0x000002u) {
            ++fFwEventCount;
            ring[fWmiSlot].nbytes = 0;
            OSSynchronizeIO();
            fWmiRing.syncForDevice();
            fWmiSlot = ceRingNext(fWmiSlot, 128);
            zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
            if (!fWmiRx.syncForDevice()) break;
            auto *nextDesc = &ring[fWmiSlot];
            zeroBytes(nextDesc, sizeof(*nextDesc));
            nextDesc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
            nextDesc->nbytes = 0;
            nextDesc->flags = 0;
            if (!fWmiRing.syncForDevice()) break;
            uint32_t nextIndex = ceRingNext(fWmiSlot, 128);
            uint32_t readback = 0;
            if (!write32(ceBase(2) + kCeDstWriteIndex, nextIndex) ||
                !read32(ceBase(2) + kCeDstWriteIndex, readback) ||
                readback != nextIndex) break;
            continue;
        }
        const auto event = Ath10kCore::Wmi::parseReadyEvent(frame + kHeaderBytes, body);
        if (!event.valid) {
            if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", event.error);
            return false;
        }
        if (fPci) {
            fPci->setProperty("Ath10kBootProbeWmiReady", true);
            fPci->setProperty("Ath10kBootProbeWmiStatus", event.status, 32);
            fPci->setProperty("Ath10kBootProbeWmiMac0", event.mac.bytes[0], 8);
            fPci->setProperty("Ath10kBootProbeWmiMac1", event.mac.bytes[1], 8);
            fPci->setProperty("Ath10kBootProbeWmiMac2", event.mac.bytes[2], 8);
            fPci->setProperty("Ath10kBootProbeWmiMac3", event.mac.bytes[3], 8);
            fPci->setProperty("Ath10kBootProbeWmiMac4", event.mac.bytes[4], 8);
            fPci->setProperty("Ath10kBootProbeWmiMac5", event.mac.bytes[5], 8);
        }
        ready = true;
        break;
    }
    if (fPci) {
        fPci->setProperty("Ath10kBootProbeWmiRxBytes", bytes, 16);
        fPci->setProperty("Ath10kBootProbeWmiFwIndicator", fwIndicator, 32);
    }
    if (!ready) {
        if (fPci) fPci->setProperty("Ath10kBootProbeWmiError", "timeout");
        return false;
    }
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    fWmiReady = true;
    if (fWmiCredits == 0) fWmiCredits = fHtcCredits ? fHtcCredits : 2;
    if (fWmiCredits == 0) fWmiCredits = 2;
    return true;
}

IOReturn Ath10kPciDevice::newUserClient(task_t owningTask, void *securityID,
                                          UInt32 type, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    auto *client = new Ath10kDiagUserClient;
    if (!client) return kIOReturnNoMemory;
    client->setDevice(this);
    if (!client->initWithTask(owningTask, securityID, type) ||
        !client->attach(this) || !client->start(this)) {
        client->release();
        return kIOReturnNoResources;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool Ath10kPciDevice::prepareWmiTx() {
    using namespace Ath10kCore::Reg;
    if (!fWmiTxRing.allocated() &&
        !fWmiTxRing.allocate(32 * kCeDescriptorSize, kCeRingAlign, fMapper, DmaBuffer::Role::Ring)) {
        if (fPci) fPci->setProperty("Ath10kDiagWmiTxError", "ring-alloc");
        return false;
    }
    if (!fWmiTxBuffer.allocated() &&
        !fWmiTxBuffer.allocate(2048, kCeRingAlign, fMapper, DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagWmiTxError", "buffer-alloc");
        return false;
    }
    zeroBytes(fWmiTxRing.virtualAddress(), static_cast<size_t>(fWmiTxRing.length()));
    if (!fWmiTxRing.syncForDevice()) return false;

    // WMI_CONTROL uplink pipe is CE3 on QCA6174/QCA9377.
    const uint32_t base = ceBase(3);
    uint32_t ctrl1 = 0;
    if (!read32(base + kCeCtrl1, ctrl1)) return false;
    ctrl1 &= ~(kCeCtrl1DmaxMask | kCeCtrl1SrcByteSwapMask);
    ctrl1 |= (2048u & kCeCtrl1DmaxMask);
    if (!write32(base + kCeSrcRingBaseLo, static_cast<uint32_t>(fWmiTxRing.dmaAddress())) ||
        !write32(base + kCeSrcRingSize, 32) ||
        !write32(base + kCeCtrl1, ctrl1) ||
        !write32(base + kCeSrcWatermark, watermarkValue(0, 32)))
        return false;
    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeSrcWriteIndex, slot) ||
        !read32(base + kCeCurrentSrcRead, read)) return false;
    if (slot >= 32 || read != slot) {
        if (fPci) {
            fPci->setProperty("Ath10kDiagWmiTxError", "ce3-ring-not-idle");
            fPci->setProperty("Ath10kDiagWmiTxWrite", slot, 32);
            fPci->setProperty("Ath10kDiagWmiTxRead", read, 32);
        }
        return false;
    }
    return true;
}

void Ath10kPciDevice::parseWmiCredits(const uint8_t *raw, uint32_t bytes) {
    // HTC trailer-present 是 bit1（0x02）；bit0 是 more-block。
    if (!raw || bytes < 8 ||
        !(raw[1] & Ath10kCore::Htc::kTrailerPresent)) return;
    const uint32_t payload = Ath10kCore::readLe16(raw + 2);
    const uint32_t declared = 8 + payload;
    const uint32_t trailer = raw[4];
    if (trailer < 4 || trailer > payload || declared > bytes) return;
    const uint32_t end = declared - trailer;
    const uint32_t total = fHtcCredits ? fHtcCredits : 2;
    for (uint32_t p = end; p + 4 <= declared;) {
        const uint32_t id = raw[p], len = raw[p + 1];
        p += 4;
        if (len > declared - p) break;
        if (id == 1 && len && !(len % 4)) {
            for (uint32_t i = 0; i < len; i += 4) {
                if (raw[p + i] != 2) continue; // WMI endpoint
                const uint32_t count = raw[p + i + 1];
                fWmiCredits = static_cast<uint16_t>(
                    fWmiCredits + count > total ? total : fWmiCredits + count);
            }
        }
        p += len;
    }
}

void Ath10kPciDevice::drainWmiEvents() {
    using namespace Ath10kCore::Reg;
    if (!fWmiRing.allocated() || !fWmiRx.allocated()) return;
    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    uint32_t drained = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if (!fWmiRing.syncFromDevice()) break;
        if (ring[fWmiSlot].nbytes == 0) break;
        if (fWmiRx.syncFromDevice())
            parseWmiCredits(static_cast<const uint8_t *>(fWmiRx.virtualAddress()),
                            ring[fWmiSlot].nbytes);
        ring[fWmiSlot].nbytes = 0;
        OSSynchronizeIO();
        fWmiRing.syncForDevice();
        fWmiSlot = ceRingNext(fWmiSlot, 128);
        zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
        if (!fWmiRx.syncForDevice()) break;
        auto *desc = &ring[fWmiSlot];
        zeroBytes(desc, sizeof(*desc));
        desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
        desc->nbytes = 0;
        desc->flags = 0;
        if (!fWmiRing.syncForDevice()) break;
        uint32_t next = ceRingNext(fWmiSlot, 128);
        uint32_t back = 0;
        if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
            !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
        ++drained;
    }
    if (fPci && drained) fPci->setProperty("Ath10kDiagWmiDrained", drained, 32);
}

bool Ath10kPciDevice::wmiSendFrame(const uint8_t *frame, uint32_t bytes) {
    using namespace Ath10kCore::Reg;
    if (!frame || bytes < 8 || bytes > 2048 || !fWmiTxRing.allocated() ||
        !fWmiTxBuffer.allocated()) return false;
    drainWmiEvents();
    // WMI 端点 credit 必须从 HTC trailer 回收；发送前按 credit size 计算
    // 消耗，不足时等待 credit report，避免固件静默丢弃命令。
    uint32_t cost = 1;
    if (fHtcCreditSize)
        cost = (bytes + fHtcCreditSize - 1) / fHtcCreditSize;
    for (uint32_t waited = 0; fWmiCredits < cost && waited < 200; ++waited) {
        drainWmiEvents();
        if (fWmiCredits < cost) drainRuntimeCe1Credits(5);
        if (fWmiCredits >= cost) break;
        IOSleep(5);
    }
    if (fWmiCredits < cost) {
        // 诊断阶段不阻塞发送：若固件仍接受该命令，说明 credit report
        // 走的是我们尚未覆盖的路径；若被丢弃，后续现象会区分。
        if (fPci) {
            fPci->setProperty("Ath10kDiagWmiTxError", "no-credit");
            fPci->setProperty("Ath10kDiagWmiCreditOverride",
                              static_cast<uint64_t>(++fWmiCreditOverrides), 32);
        }
    } else {
        fWmiCredits = static_cast<uint16_t>(fWmiCredits - cost);
    }
    if (fPci) fPci->setProperty("Ath10kDiagWmiCredits", fWmiCredits, 16);
    zeroBytes(fWmiTxBuffer.virtualAddress(), static_cast<size_t>(fWmiTxBuffer.length()));
    copyBytes(fWmiTxBuffer.virtualAddress(), frame, bytes);
    static_cast<uint8_t *>(fWmiTxBuffer.virtualAddress())[5] = fHtcTxSeq++;
    if (!fWmiTxBuffer.syncForDevice()) return false;

    const uint32_t base = ceBase(3);
    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeSrcWriteIndex, slot) ||
        !read32(base + kCeCurrentSrcRead, read)) return false;
    if (slot >= 32 || read != slot) {
        if (fPci) fPci->setProperty("Ath10kDiagWmiTxError", "ce3-not-idle");
        return false;
    }
    const uint32_t next = ceRingNext(slot, 32);
    auto *ring = static_cast<CeDescriptor *>(fWmiTxRing.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fWmiTxBuffer.dmaAddress());
    ring[slot].nbytes = static_cast<uint16_t>(bytes);
    ring[slot].flags = 8; // WMI endpoint 2 << 2
    if (!fWmiTxRing.syncForDevice()) return false;
    uint32_t value = 0;
    if (!write32(base + kCeSrcWriteIndex, next) ||
        !read32(base + kCeSrcWriteIndex, value) || value != next) {
        if (fPci) fPci->setProperty("Ath10kDiagWmiTxError", "ce3-doorbell");
        return false;
    }
    bool done = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(base + kCeCurrentSrcRead, read)) break;
        if (read == next) { done = true; break; }
        IOSleep(10);
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagWmiTxSlot", slot, 32);
        fPci->setProperty("Ath10kDiagWmiTxNext", next, 32);
        fPci->setProperty("Ath10kDiagWmiTxLastRead", read, 32);
        fPci->setProperty("Ath10kDiagWmiTxDone", done);
    }
    return done;
}

bool Ath10kPciDevice::wmiInit() {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!fWmiReady || !prepareWmiRx()) return false;
    if (!fWmiCredits) fWmiCredits = fHtcCredits ? fHtcCredits : 2;
    uint8_t frame[2048];
    const uint32_t length = Ath10kCore::Wmi::buildInit(
        frame, sizeof(frame), 2, 0, 2, nullptr, nullptr, 0);
    if (!length) {
        if (fPci) fPci->setProperty("Ath10kDiagInitError", "build-failed");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagInitFrameBytes", length, 32);
    if (!prepareWmiTx() || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagInitError", "tx-failed");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagInitTx", "ok");

    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    uint8_t response[4096];
    uint16_t bytes = 0;
    bool done = false;
    uint32_t eventId = 0;
    for (uint32_t waited = 0; waited <= 5000; waited += 10) {
        if (!fWmiRing.syncFromDevice()) break;
        bytes = ring[fWmiSlot].nbytes;
        if (bytes == 0) { IOSleep(10); continue; }
        if (!fWmiRx.syncFromDevice()) break;
        parseWmiCredits(static_cast<const uint8_t *>(fWmiRx.virtualAddress()), bytes);
        copyBytes(response, fWmiRx.virtualAddress(), bytes);
        Header header{};
        if (!parseHeader(response, bytes, header) || header.endpoint != 2) break;
        const uint32_t body = header.payloadLength - header.trailerLength;
        if (body < 4) break;
        eventId = Ath10kCore::Wmi::read32(response + kHeaderBytes) & 0x00ffffffu;
        if (fPci) fPci->setProperty("Ath10kDiagInitEventId", eventId, 32);
        if (eventId == 0x000002u) {
            const auto event = Ath10kCore::Wmi::parseReadyEvent(response + kHeaderBytes, body);
            if (!event.valid) {
                if (fPci) fPci->setProperty("Ath10kDiagInitError", event.error);
                break;
            }
            for (uint32_t i = 0; i < 6; ++i) fWmiMac[i] = event.mac.bytes[i];
            if (fPci) {
                fPci->setProperty("Ath10kDiagInitOk", true);
                fPci->setProperty("Ath10kDiagWmiMac0", fWmiMac[0], 8);
                fPci->setProperty("Ath10kDiagWmiMac1", fWmiMac[1], 8);
                fPci->setProperty("Ath10kDiagWmiMac2", fWmiMac[2], 8);
                fPci->setProperty("Ath10kDiagWmiMac3", fWmiMac[3], 8);
                fPci->setProperty("Ath10kDiagWmiMac4", fWmiMac[4], 8);
                fPci->setProperty("Ath10kDiagWmiMac5", fWmiMac[5], 8);
            }
            done = true;
            break;
        }
        // Available/credit events are not INIT responses; re-arm CE2.
        ring[fWmiSlot].nbytes = 0;
        OSSynchronizeIO();
        fWmiRing.syncForDevice();
        fWmiSlot = ceRingNext(fWmiSlot, 128);
        zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
        if (!fWmiRx.syncForDevice()) break;
        auto *desc = &ring[fWmiSlot];
        zeroBytes(desc, sizeof(*desc));
        desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
        desc->nbytes = 0;
        desc->flags = 0;
        if (!fWmiRing.syncForDevice()) break;
        uint32_t next = ceRingNext(fWmiSlot, 128);
        uint32_t back = 0;
        if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
            !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
    }
    if (fPci) fPci->setProperty("Ath10kDiagInitRxBytes", bytes, 16);
    if (!done) {
        if (fPci) fPci->setProperty("Ath10kDiagInitError", "timeout");
        return false;
    }
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    fWmiInitDone = true;
    return true;
}

bool Ath10kPciDevice::wmiScan() {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!fWmiReady || !prepareWmiRx() || !prepareWmiTx()) return false;
    fScanBssCount = 0;
    fScanEventCount = 0;
    fScanParseErrors = 0;
    fScanCache.clear();
    fScanCache.beginScan(++fScanGeneration);
    if (fPci) {
        fPci->setProperty("Ath10kDiagScanBssCount", static_cast<UInt64>(0), 32);
        fPci->setProperty("Ath10kDiagScanBss0", "");
        fPci->setProperty("Ath10kDiagScanBss1", "");
        fPci->setProperty("Ath10kDiagScanBss2", "");
        fPci->setProperty("Ath10kDiagScanBss3", "");
        fPci->setProperty("Ath10kDiagScanBss4", "");
        fPci->setProperty("Ath10kDiagScanBss5", "");
        fPci->setProperty("Ath10kDiagScanBss6", "");
        fPci->setProperty("Ath10kDiagScanBss7", "");
        fPci->setProperty("Ath10kDiagScanCache0", "");
        fPci->setProperty("Ath10kDiagScanCache1", "");
        fPci->setProperty("Ath10kDiagScanCache2", "");
        fPci->setProperty("Ath10kDiagScanCache3", "");
        fPci->setProperty("Ath10kDiagScanCache4", "");
        fPci->setProperty("Ath10kDiagScanCache5", "");
        fPci->setProperty("Ath10kDiagScanCache6", "");
        fPci->setProperty("Ath10kDiagScanCache7", "");
    }
    static const uint16_t channels[] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };
    const uint32_t count = sizeof(channels) / sizeof(channels[0]);
    uint8_t frame[2048];
    uint32_t length = Ath10kCore::Wmi::buildScanChanList(
        frame, sizeof(frame), 2, fHtcTxSeq, channels, count);
    if (!length || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagScanError", "chan-list-tx");
        return false;
    }
    fHtcTxSeq++;
    length = Ath10kCore::Wmi::buildStartScan(
        frame, sizeof(frame), 2, fHtcTxSeq, channels, count, false);
    if (!length || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagScanError", "start-tx");
        return false;
    }
    fHtcTxSeq++;
    if (fPci) fPci->setProperty("Ath10kDiagScanSubmitted", true);

    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    uint8_t response[4096];
    bool done = false;
    bool terminalSeen = false;
    uint32_t terminalAt = 0;
    for (uint32_t waited = 0; waited <= 10000; waited += 10) {
        if (terminalSeen && waited >= terminalAt + 500u) { done = true; break; }
        if (!fWmiRing.syncFromDevice()) break;
        const uint16_t bytes = ring[fWmiSlot].nbytes;
        if (bytes == 0) { IOSleep(10); continue; }
        if (!fWmiRx.syncFromDevice()) break;
        parseWmiCredits(static_cast<const uint8_t *>(fWmiRx.virtualAddress()), bytes);
        copyBytes(response, fWmiRx.virtualAddress(), bytes);
        Header header{};
        if (!parseHeader(response, bytes, header) || header.endpoint != 2) break;
        const uint32_t body = header.payloadLength - header.trailerLength;
        if (body < 4) break;
        const uint32_t eventId =
            Ath10kCore::Wmi::read32(response + kHeaderBytes) & 0x00ffffffu;
        if (fPci) fPci->setProperty("Ath10kDiagScanEventId", eventId, 32);
        if (eventId == 0x007001u) {
            const uint8_t *wmi = response + kHeaderBytes;
            uint32_t pos = 4;
            uint32_t channel = 0, snr = 0, mgmtLen = 0, mgmtStatus = 0;
            const uint8_t *mgmt = nullptr;
            uint32_t mgmtBytes = 0;
            while (pos + 4 <= body) {
                const uint16_t len = Ath10kCore::readLe16(wmi + pos);
                const uint16_t tag = Ath10kCore::readLe16(wmi + pos + 2);
                pos += 4;
                if (len > body - pos) break;
                if (tag == 44 && len >= 40) {
                    channel = Ath10kCore::readLe32(wmi + pos);
                    snr = Ath10kCore::readLe32(wmi + pos + 4);
                    mgmtLen = Ath10kCore::readLe32(wmi + pos + 16);
                    mgmtStatus = Ath10kCore::readLe32(wmi + pos + 20);
                } else if (tag == 17) {
                    mgmt = wmi + pos;
                    mgmtBytes = len;
                }
                pos += len;
            }
            if (mgmt && mgmtBytes && mgmtLen && mgmtStatus == 0) {
                Ath10kCore::BssEntry entry{};
                const uint32_t frameBytes = mgmtLen < mgmtBytes ? mgmtLen : mgmtBytes;
                const char *error = Ath10kCore::parseBeaconOrProbe(
                    mgmt, frameBytes, static_cast<uint16_t>(channel),
                    static_cast<int16_t>(snr), entry);
                if (!error && !entry.bssid.isZero()) {
                    fScanCache.addOrUpdate(entry, 0);
                    if (fScanBssCount < 8) fScanBss[fScanBssCount] = entry;
                    ++fScanBssCount;
                    if (fPci) {
                        fPci->setProperty("Ath10kDiagScanBssCount", fScanBssCount, 32);
                        if (fScanBssCount <= 8) {
                            const auto &e = fScanBss[fScanBssCount - 1];
                            char key[32];
                            char value[192];
                            char ssid[33];
                            const uint32_t ssidLength =
                                e.ssidLength < sizeof(ssid) - 1 ? e.ssidLength : sizeof(ssid) - 1;
                            copyBytes(ssid, e.ssid, ssidLength);
                            ssid[ssidLength] = 0;
                            snprintf(key, sizeof(key), "Ath10kDiagScanBss%u", fScanBssCount - 1);
                            snprintf(value, sizeof(value),
                                     "%02x:%02x:%02x:%02x:%02x:%02x ch=%u rssi=%d ssid=%s",
                                     e.bssid.bytes[0], e.bssid.bytes[1], e.bssid.bytes[2],
                                     e.bssid.bytes[3], e.bssid.bytes[4], e.bssid.bytes[5],
                                     e.channel, e.rssiDbm, ssid);
                            fPci->setProperty(key, value);
                        }
                    }
                } else if (fPci) {
                    ++fScanParseErrors;
                    fPci->setProperty("Ath10kDiagScanBssError", error);
                    fPci->setProperty("Ath10kDiagScanBssErrorCount", fScanParseErrors, 32);
                }
            }
            // Re-arm and keep waiting for the terminal scan event.
            ring[fWmiSlot].nbytes = 0;
            OSSynchronizeIO();
            fWmiRing.syncForDevice();
            fWmiSlot = ceRingNext(fWmiSlot, 128);
            zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
            if (!fWmiRx.syncForDevice()) break;
            auto *desc = &ring[fWmiSlot];
            zeroBytes(desc, sizeof(*desc));
            desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
            desc->nbytes = 0;
            desc->flags = 0;
            if (!fWmiRing.syncForDevice()) break;
            uint32_t next = ceRingNext(fWmiSlot, 128);
            uint32_t back = 0;
            if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
                !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
            continue;
        }
        if (eventId == 0x003001u) {
            const auto scan = Ath10kCore::Wmi::parseScanEvent(
                response + kHeaderBytes, body,
                Ath10kCore::Wmi::kScanRequestor, Ath10kCore::Wmi::kScanIdBase);
            if (!scan.valid) {
                if (fPci) fPci->setProperty("Ath10kDiagScanError", scan.error);
                return false;
            }
            ++fScanEventCount;
            if (fPci) {
                fPci->setProperty("Ath10kDiagScanType", scan.type, 32);
                fPci->setProperty("Ath10kDiagScanReason", scan.reason, 32);
                fPci->setProperty("Ath10kDiagScanFrequency", scan.frequency, 32);
                fPci->setProperty("Ath10kDiagScanStarted", scan.started);
                fPci->setProperty("Ath10kDiagScanTerminal", scan.terminal);
                fPci->setProperty("Ath10kDiagScanEventCount", fScanEventCount, 32);
            }
            if (scan.terminal) {
                terminalSeen = true;
                terminalAt = waited;
            }
            // STARTED/terminal events do not close the RX window immediately;
            // firmware may deliver BSS MGMT events just after terminal.
            // Re-arm CE2 and drain a short post-terminal window.
            ring[fWmiSlot].nbytes = 0;
            OSSynchronizeIO();
            fWmiRing.syncForDevice();
            fWmiSlot = ceRingNext(fWmiSlot, 128);
            zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
            if (!fWmiRx.syncForDevice()) break;
            auto *desc = &ring[fWmiSlot];
            zeroBytes(desc, sizeof(*desc));
            desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
            desc->nbytes = 0;
            desc->flags = 0;
            if (!fWmiRing.syncForDevice()) break;
            uint32_t next = ceRingNext(fWmiSlot, 128);
            uint32_t back = 0;
            if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
                !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
            continue;
        }
        ring[fWmiSlot].nbytes = 0;
        OSSynchronizeIO();
        fWmiRing.syncForDevice();
        fWmiSlot = ceRingNext(fWmiSlot, 128);
        zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
        if (!fWmiRx.syncForDevice()) break;
        auto *desc = &ring[fWmiSlot];
        zeroBytes(desc, sizeof(*desc));
        desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
        desc->nbytes = 0;
        desc->flags = 0;
        if (!fWmiRing.syncForDevice()) break;
        uint32_t next = ceRingNext(fWmiSlot, 128);
        uint32_t back = 0;
        if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
            !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
    }
    if (!terminalSeen) {
        if (fPci) fPci->setProperty("Ath10kDiagScanError", "timeout");
        return false;
    }
    done = true;
    fScanCache.finishScan(Ath10kCore::Status::Ok);
    if (fPci) {
        char summary[80];
        snprintf(summary, sizeof(summary), "bss=%u cache=%u events=%u",
                 fScanBssCount, fScanCache.size(), fScanEventCount);
        fPci->setProperty("Ath10kDiagScanSummary", summary);
        fPci->setProperty("Ath10kDiagScanBssCount", static_cast<UInt64>(fScanBssCount), 32);
        fPci->setProperty("Ath10kDiagScanCacheCount", static_cast<UInt64>(fScanCache.size()), 32);
        uint32_t shown = 0;
        char list[512];
        uint32_t listLength = 0;
        list[0] = 0;
        for (uint32_t i = 0; i < 64 && shown < 8; ++i) {
            const auto *cached = fScanCache.at(i);
            if (!cached) break;
            if (cached->bssid.isZero()) continue;
            char key[40];
            char value[192];
            char ssid[33];
            const uint32_t ssidLength =
                cached->ssidLength < sizeof(ssid) - 1 ? cached->ssidLength : sizeof(ssid) - 1;
            copyBytes(ssid, cached->ssid, ssidLength);
            ssid[ssidLength] = 0;
            snprintf(key, sizeof(key), "Ath10kDiagScanCache%u", shown);
            snprintf(value, sizeof(value),
                     "%02x:%02x:%02x:%02x:%02x:%02x ch=%u rssi=%d ssid=%s",
                     cached->bssid.bytes[0], cached->bssid.bytes[1], cached->bssid.bytes[2],
                     cached->bssid.bytes[3], cached->bssid.bytes[4], cached->bssid.bytes[5],
                     cached->channel, cached->rssiDbm, ssid);
            fPci->setProperty(static_cast<const char *>(key), value);
            const int written = snprintf(list + listLength, sizeof(list) - listLength,
                                         "%s%s", shown ? " | " : "", value);
            if (written > 0 && static_cast<uint32_t>(written) < sizeof(list) - listLength)
                listLength += static_cast<uint32_t>(written);
            ++shown;
        }
        fPci->setProperty("Ath10kDiagScanCacheList", list);
        fPci->setProperty("Ath10kDiagScanCacheShown", static_cast<UInt64>(shown), 32);
        fPci->setProperty("Ath10kDiagScanCacheRejectedZero",
                          static_cast<UInt64>(fScanCache.rejectedZero()), 32);
        fPci->setProperty("Ath10kDiagScanCacheRejectedMulticast",
                          static_cast<UInt64>(fScanCache.rejectedMulticast()), 32);
        fPci->setProperty("Ath10kDiagScanCacheRejectedFull",
                          static_cast<UInt64>(fScanCache.rejectedFull()), 32);
    }
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    return true;
}

bool Ath10kPciDevice::httRxSetup() {
    using namespace Ath10kCore::Reg;
    // 与 Linux ath10k v6.12 的 HTT RX ring ABI 对齐：RX ring 固定 2048 项，
    // 前 1023 项指向接收池，其余项保持为 0；index 记录已投递 buffer 数。
    // 之前使用 512 个 buffer 且跨项复用地址，firmware 会拒绝该 ring。
    static constexpr uint32_t kPoolBuffers = 1023;
    static constexpr uint32_t kRingEntries = 2048;
    static constexpr uint32_t kBufferBytes = 2048;
    if (!fHttRxPool.allocated() &&
        !fHttRxPool.allocate(kPoolBuffers * kBufferBytes, 128, fMapper,
                             DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "pool-alloc");
        return false;
    }
    if (!fHttRxRing.allocated() &&
        !fHttRxRing.allocate(kRingEntries * 4, 128, fMapper,
                             DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ring-alloc");
        return false;
    }
    if (!fHttRxIndex.allocated() &&
        !fHttRxIndex.allocate(4, 4, fMapper, DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "index-alloc");
        return false;
    }
    zeroBytes(fHttRxPool.virtualAddress(), static_cast<size_t>(fHttRxPool.length()));
    zeroBytes(fHttRxRing.virtualAddress(), static_cast<size_t>(fHttRxRing.length()));
    zeroBytes(fHttRxIndex.virtualAddress(), 4);
    auto *ring = static_cast<uint8_t *>(fHttRxRing.virtualAddress());
    const uint32_t poolBase = static_cast<uint32_t>(fHttRxPool.dmaAddress());
    for (uint32_t i = 0; i < kRingEntries; ++i) {
        const uint32_t address = i < kPoolBuffers ? poolBase + i * kBufferBytes : 0;
        Ath10kCore::writeLe32(ring + 4 * i, address);
    }
    auto *index = static_cast<uint32_t *>(fHttRxIndex.virtualAddress());
    *index = kPoolBuffers;
    if (!fHttRxPool.syncForDevice() || !fHttRxRing.syncForDevice() ||
        !fHttRxIndex.syncForDevice()) return false;

    if (!fHttTxBuffer.allocated() &&
        !fHttTxBuffer.allocate(64, 8, fMapper, DmaBuffer::Role::Payload)) return false;
    auto *txRing = static_cast<CeDescriptor *>(fHttTxRing.virtualAddress());
    const uint32_t ce4 = ceBase(4);

    // Stage 4: HTT RX_RING_CFG，走 CE4 / HTT endpoint 1。
    uint8_t stage4[48];
    zeroBytes(stage4, sizeof(stage4));
    stage4[0] = 1;
    stage4[2] = 40;
    stage4[5] = static_cast<uint8_t>(fHtcTxSeq++);
    stage4[8] = 2;
    stage4[9] = 1;
    Ath10kCore::writeLe32(stage4 + 12, static_cast<uint32_t>(fHttRxIndex.dmaAddress()));
    Ath10kCore::writeLe32(stage4 + 16, static_cast<uint32_t>(fHttRxRing.dmaAddress()));
    Ath10kCore::writeLe16(stage4 + 20, kRingEntries);
    Ath10kCore::writeLe16(stage4 + 22, kBufferBytes);
    Ath10kCore::writeLe16(stage4 + 24, 0xffff);
    Ath10kCore::writeLe16(stage4 + 26, kPoolBuffers);
    const uint16_t offsets[] = {59, 75, 21, 31, 3, 20, 6, 10, 1, 2};
    for (uint32_t i = 0; i < 10; ++i)
        Ath10kCore::writeLe16(stage4 + 28 + 2 * i, offsets[i]);

    uint32_t slot = 0, read = 0;
    if (!read32(ce4 + kCeSrcWriteIndex, slot) ||
        !read32(ce4 + kCeCurrentSrcRead, read)) return false;
    if (slot >= kHttH2TSrcEntries || read != slot) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ce4-not-idle");
        return false;
    }
    zeroBytes(fHttTxBuffer.virtualAddress(), static_cast<size_t>(fHttTxBuffer.length()));
    copyBytes(fHttTxBuffer.virtualAddress(), stage4, sizeof(stage4));
    if (!fHttTxBuffer.syncForDevice()) return false;
    zeroBytes(&txRing[slot], sizeof(CeDescriptor));
    txRing[slot].address = static_cast<uint32_t>(fHttTxBuffer.dmaAddress());
    txRing[slot].nbytes = sizeof(stage4);
    txRing[slot].flags = 4; // HTT endpoint 1
    if (!fHttTxRing.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kHttH2TSrcEntries);
    uint32_t back = 0;
    if (!write32(ce4 + kCeSrcWriteIndex, next) ||
        !read32(ce4 + kCeSrcWriteIndex, back) || back != next) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ring-cfg-doorbell");
        return false;
    }
    bool ringDone = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(ce4 + kCeCurrentSrcRead, read)) break;
        if (read == next) { ringDone = true; break; }
        IOSleep(10);
    }
    if (fPci) fPci->setProperty("Ath10kDiagHttRxRingDone", ringDone);
    if (!ringDone) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ring-cfg-tx-timeout");
        return false;
    }

    // Stage 5: HTT AMPDU/AMSDU limit，必须在 RX_RING_CFG 之后。
    uint8_t stage5[11];
    zeroBytes(stage5, sizeof(stage5));
    stage5[0] = 1;
    stage5[2] = 3;
    stage5[5] = static_cast<uint8_t>(fHtcTxSeq++);
    stage5[8] = 5;
    stage5[9] = 64;
    stage5[10] = 3;
    uint32_t slot5 = 0, read5 = 0;
    if (!read32(ce4 + kCeSrcWriteIndex, slot5) ||
        !read32(ce4 + kCeCurrentSrcRead, read5) ||
        slot5 >= kHttH2TSrcEntries || read5 != slot5) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ampdu-ce4-not-idle");
        return false;
    }
    zeroBytes(fHttTxBuffer.virtualAddress(), static_cast<size_t>(fHttTxBuffer.length()));
    copyBytes(fHttTxBuffer.virtualAddress(), stage5, sizeof(stage5));
    if (!fHttTxBuffer.syncForDevice()) return false;
    zeroBytes(&txRing[slot5], sizeof(CeDescriptor));
    txRing[slot5].address = static_cast<uint32_t>(fHttTxBuffer.dmaAddress());
    txRing[slot5].nbytes = sizeof(stage5);
    txRing[slot5].flags = 4;
    if (!fHttTxRing.syncForDevice()) return false;
    const uint32_t next5 = ceRingNext(slot5, kHttH2TSrcEntries);
    uint32_t back5 = 0;
    if (!write32(ce4 + kCeSrcWriteIndex, next5) ||
        !read32(ce4 + kCeSrcWriteIndex, back5) || back5 != next5) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ampdu-doorbell");
        return false;
    }
    bool ampduDone = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(ce4 + kCeCurrentSrcRead, read5)) break;
        if (read5 == next5) { ampduDone = true; break; }
        IOSleep(10);
    }
    if (fPci) fPci->setProperty("Ath10kDiagHttAmpduDone", ampduDone);
    if (!ampduDone) {
        if (fPci) fPci->setProperty("Ath10kDiagHttRxError", "ampdu-tx-timeout");
        return false;
    }
    fHttRxDone = true;
    if (fPci) {
        fPci->setProperty("Ath10kDiagHttRxSetup", "complete");
        fPci->setProperty("Ath10kDiagHttRxPoolBuffers", kPoolBuffers, 32);
        fPci->setProperty("Ath10kDiagHttRxRingEntries", kRingEntries, 32);
        fPci->setProperty("Ath10kDiagHttRxPoolDma", poolBase, 32);
        fPci->setProperty("Ath10kDiagHttRxRingDma",
                          static_cast<uint32_t>(fHttRxRing.dmaAddress()), 32);
    }
    return true;
}

bool Ath10kPciDevice::vdevStart() {
    using namespace Ath10kCore::Reg;
    const Ath10kCore::BssEntry *bss = selectTarget();
    if (!bss || bss->channel == 0) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevError", "no-bss");
        return false;
    }
    if (!prepareWmiTx()) return false;
    if (!fRefConnState) fRefConnState = new Ath10k::ConnectionState{};
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    zeroBytes(ref, sizeof(*ref));
    // ConnectionState 含带默认构造的 RegulatoryPolicy；清零后必须恢复其
    // 世界默认域（"00"），否则 regulatoryPower() 返回 0，VDEV_START 构建失败。
    ref->regulatory = Ath10k::RegulatoryPolicy{};
    ref->firmwareHT = 1;
    ref->vhtRxMap = 0xffff;
    ref->vhtTxMap = 0xffff;
    ref->vhtMap = 0xffff;
    ref->peerSMPS = 255;
    ref->phyReason = "not-negotiated";
    ref->rfChains = 1;
    ref->nss = 1;
    ref->width = 20;
    ref->negotiatedWidth = 20;
    ref->negotiatedNSS = 1;
    ref->error = "none";
    ref->txPowerHalfDbm = 20;
    ref->wmiSequence = 10;
    ref->httSequence = 3;
    for (uint32_t i = 0; i < 6; ++i) {
        ref->bssid[i] = bss->bssid.bytes[i];
        ref->local[i] = fWmiMac[i];
    }
    ref->ssidLength = bss->ssidLength;
    copyBytes(ref->ssid, bss->ssid, bss->ssidLength);
    ref->operatingChannel = bss->channel;
    ref->centerChannel = bss->centerChannel ? bss->centerChannel : bss->channel;
    ref->stage = Ath10k::LinkStage::Start;
    ref->ap.beaconInterval = bss->beaconInterval ? bss->beaconInterval : 100;
    ref->ap.dtimPeriod = 2;
    ref->ap.timPresent = true;
    ref->ap.capabilities = bss->capability;
    ref->ap.rateCount = bss->rateCount;
    copyBytes(ref->ap.rates, bss->rates, bss->rateCount);
    const bool ht = bss->htCap[0] != 0 || bss->htCap[1] != 0;
    // VHT/802.11ac 只适用于 5GHz；2.4GHz BSS 即使带 VHT IE 也不能启用，
    // 否则 VDEV_START 会宣告 VHT20@2.4G，固件 TX 可能直接 NOACK。
    const bool vht = bss->fiveGhz && (bss->vhtCap[0] != 0 || bss->vhtCap[1] != 0);
    ref->htEnabled = ht;
    ref->vhtEnabled = vht;
    if (ht) {
        copyBytes(ref->ap.ht, bss->htCap, sizeof(ref->ap.ht));
        copyBytes(ref->ap.htOp, bss->htOp, sizeof(ref->ap.htOp));
        ref->ap.htPresent = true;
        ref->ap.htOperation = bss->htOp[0] != 0;
    }
    if (vht) {
        copyBytes(ref->ap.vht, bss->vhtCap, sizeof(ref->ap.vht));
        copyBytes(ref->ap.vhtOp, bss->vhtOp, sizeof(ref->ap.vhtOp));
        ref->ap.vhtPresent = true;
        ref->ap.vhtOperation = bss->vhtOp[0] != 0;
    }
    uint8_t frame[256];
    const uint32_t length = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, *ref);
    if (!length) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevError", "start-build");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagVdevStartFreq",
                          Ath10kCore::readLe32(frame + 92), 32);
        fPci->setProperty("Ath10kDiagVdevStartCenterFreq",
                          Ath10kCore::readLe32(frame + 96), 32);
        fPci->setProperty("Ath10kDiagVdevStartPhyMode",
                          Ath10kCore::readLe32(frame + 104), 32);
        fPci->setProperty("Ath10kDiagVdevStartPower",
                          Ath10kCore::readLe32(frame + 108), 32);
    }
    if (!wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevError", "start-tx");
        return false;
    }
    // Wait for VDEV_START response (event 0x5001, TLV 40) before auth.
    uint32_t startStatus = 0xffffffffu;
    bool startResponse = false;
    if (fWmiRing.allocated() && fWmiRx.allocated()) {
        auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
        for (uint32_t waited = 0; waited <= 2000 && !startResponse; waited += 10) {
            if (!fWmiRing.syncFromDevice()) break;
            const uint16_t bytes = ring[fWmiSlot].nbytes;
            if (bytes < 12 || bytes > fWmiRx.length()) { IOSleep(10); continue; }
            if (!fWmiRx.syncFromDevice()) break;
            const auto *packet = static_cast<const uint8_t *>(fWmiRx.virtualAddress());
            parseWmiCredits(packet, bytes);
            const uint32_t eventId = Ath10kCore::Wmi::read32(packet + 8) & 0x00ffffffu;
            if (eventId == 0x005001u) {
                uint32_t p = 12;
                const uint32_t end = 8 + (static_cast<uint32_t>(packet[2]) |
                                           (static_cast<uint32_t>(packet[3]) << 8));
                while (p + 4 <= end) {
                    const uint16_t len = Ath10kCore::readLe16(packet + p);
                    const uint16_t tag = Ath10kCore::readLe16(packet + p + 2);
                    p += 4;
                    if (len > end - p) break;
                    if (tag == 40 && len >= 16) {
                        startStatus = Ath10kCore::readLe32(packet + p + 12);
                        startResponse = true;
                        break;
                    }
                    p += len;
                }
            }
            ring[fWmiSlot].nbytes = 0;
            OSSynchronizeIO();
            fWmiRing.syncForDevice();
            fWmiSlot = ceRingNext(fWmiSlot, 128);
            zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
            if (!fWmiRx.syncForDevice()) break;
            auto *desc = &ring[fWmiSlot];
            zeroBytes(desc, sizeof(*desc));
            desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
            desc->nbytes = 0;
            desc->flags = 0;
            if (!fWmiRing.syncForDevice()) break;
            uint32_t next = ceRingNext(fWmiSlot, 128);
            uint32_t back = 0;
            if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
                !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
        }
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagVdevStartResponse", startResponse);
        if (startResponse) fPci->setProperty("Ath10kDiagVdevStartStatus", startStatus, 32);
        else fPci->setProperty("Ath10kDiagVdevError", "start-response-timeout");
    }
    if (!startResponse || startStatus != 0) return false;
    if (fPci) {
        char ssid[33];
        const uint32_t ssidLength = bss->ssidLength < sizeof(ssid) - 1
                                        ? bss->ssidLength : sizeof(ssid) - 1;
        copyBytes(ssid, bss->ssid, ssidLength);
        ssid[ssidLength] = 0;
        fPci->setProperty("Ath10kDiagVdevStartTx", true);
        fPci->setProperty("Ath10kDiagVdevStartSsid", ssid);
        fPci->setProperty("Ath10kDiagVdevStartChannel", bss->channel, 32);
    }
    return true;
}

const Ath10kCore::BssEntry *Ath10kPciDevice::selectTarget() const {
    if (fTargetSet) {
        const auto *entry = fScanCache.at(fTargetIndex);
        if (entry && entry->ssidLength > 0) return entry;
        return nullptr;
    }
    for (uint32_t i = 0; i < fScanCache.size(); ++i) {
        const auto *entry = fScanCache.at(i);
        if (entry && entry->ssidLength > 0) return entry;
    }
    return nullptr;
}

bool Ath10kPciDevice::wmiRadioSetup() {
    if (fWmiRadioDone) return true;
    if (!fWmiReady) return false;
    // 参考服务顺序：VDEV_CREATE 之后配置 PDEV 的 TX/RX chain mask 与
    // 功率上限。缺少这些参数时，固件可能接受 peer-create 却不产生 peer-map。
    const uint32_t params[4] = {1, 2, 3, 4};
    // CE2 只 arm 一次；每条命令之间的 credit report 由 wmiSendFrame 的
    // drain 路径回收，不能反复 prepareWmiRx 把报告冲掉。
    if (!prepareWmiRx()) return false;
    for (uint32_t i = 0; i < 4; ++i) {
        uint8_t frame[64];
        const uint32_t value = params[i] <= 2 ? 3u : 20u; // 2 chains, 10 dBm
        // 参考 buildWMIRadio 返回 bool；帧长固定 28 字节。
        if (!Ath10k::buildWMIRadio(frame, sizeof(frame), 2, params[i], value) ||
            !prepareWmiTx() || !wmiSendFrame(frame, 28)) {
            if (fPci) {
                fPci->setProperty("Ath10kDiagRadioError", "param");
                fPci->setProperty("Ath10kDiagRadioErrorParam", params[i], 32);
            }
            return false;
        }
        IOSleep(10);
    }
    fWmiRadioDone = true;
    if (fPci) fPci->setProperty("Ath10kDiagRadioSetup", "complete");
    return true;
}

bool Ath10kPciDevice::sendHttManagement(const uint8_t *frame, uint32_t bytes,
                                        const char *tag) {
    using namespace Ath10kCore::Reg;
    if (!frame || bytes < 24 || bytes > 256 || !fHttTxRing.allocated())
        return false;
    if (!fAuthPacket.allocated() &&
        !fAuthPacket.allocate(256, 128, fMapper, DmaBuffer::Role::Payload))
        return false;
    if (!fAuthCommand.allocated() &&
        !fAuthCommand.allocate(256, 128, fMapper, DmaBuffer::Role::Payload))
        return false;

    zeroBytes(fAuthPacket.virtualAddress(), static_cast<size_t>(fAuthPacket.length()));
    copyBytes(fAuthPacket.virtualAddress(), frame, bytes);
    if (!fAuthPacket.syncForDevice()) return false;

    uint8_t *cmd = static_cast<uint8_t *>(fAuthCommand.virtualAddress());
    zeroBytes(cmd, static_cast<size_t>(fAuthCommand.length()));
    const uint8_t sequence = fHttTxSequence++;
    // 参考实现每次管理帧发送都轮换 txId，避免复用已完成的 ID。
    fHttTxId = static_cast<uint16_t>((fHttTxId + 1) % 1056);
    if (!fHttTxId) fHttTxId = 1;
    cmd[0] = 1;
    cmd[1] = 0;
    cmd[5] = sequence;
    cmd[8] = 1;
    cmd[9] = 0x65;
    Ath10kCore::writeLe16(cmd + 10, 0x0c40);
    Ath10kCore::writeLe16(cmd + 12, static_cast<uint16_t>(bytes));
    Ath10kCore::writeLe16(cmd + 14, fHttTxId);
    Ath10kCore::writeLe32(cmd + 16, static_cast<uint32_t>(fAuthPacket.dmaAddress()));
    Ath10kCore::writeLe32(cmd + 20, 0xffffu);
    const uint32_t prefetch = bytes < 50 ? bytes : 50;
    copyBytes(cmd + 24, frame, prefetch);
    const uint32_t commandBytes = 24 + ((prefetch + 3) & ~3u);
    Ath10kCore::writeLe16(cmd + 2, static_cast<uint16_t>(commandBytes - 8));
    if (!fAuthCommand.syncForDevice()) return false;

    const uint32_t base = ceBase(4);
    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeSrcWriteIndex, slot) ||
        !read32(base + kCeCurrentSrcRead, read)) return false;
    if (slot >= kHttH2TSrcEntries || read != slot) {
        if (fPci) fPci->setProperty("Ath10kDiagMgmtTxError", "ce4-not-idle");
        return false;
    }
    auto *ring = static_cast<CeDescriptor *>(fHttTxRing.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fAuthCommand.dmaAddress());
    ring[slot].nbytes = static_cast<uint16_t>(commandBytes);
    ring[slot].flags = 4; // HTT endpoint 1
    if (!fHttTxRing.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kHttH2TSrcEntries);
    uint32_t back = 0;
    if (!write32(base + kCeSrcWriteIndex, next) ||
        !read32(base + kCeSrcWriteIndex, back) || back != next) {
        if (fPci) fPci->setProperty("Ath10kDiagMgmtTxError", "doorbell");
        return false;
    }
    bool done = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(base + kCeCurrentSrcRead, read)) break;
        if (read == next) { done = true; break; }
        IOSleep(10);
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagMgmtTxTag", tag);
        fPci->setProperty("Ath10kDiagMgmtTxId", fHttTxId, 16);
        fPci->setProperty("Ath10kDiagMgmtTxDone", done);
    }
    return done;
}

bool Ath10kPciDevice::sendHttEthernet(const uint8_t *frame, uint32_t bytes,
                                     const char *tag) {
    using namespace Ath10kCore::Reg;
    if (!frame || bytes < 14 || bytes > 2048 || !fHttTxRing.allocated())
        return false;
    if (!fAuthPacket.allocated() &&
        !fAuthPacket.allocate(2048, 128, fMapper, DmaBuffer::Role::Payload))
        return false;
    if (!fAuthFragments.allocated() &&
        !fAuthFragments.allocate(16, 16, fMapper, DmaBuffer::Role::Payload))
        return false;
    if (!fAuthCommand.allocated() &&
        !fAuthCommand.allocate(256, 128, fMapper, DmaBuffer::Role::Payload))
        return false;

    zeroBytes(fAuthPacket.virtualAddress(), static_cast<size_t>(fAuthPacket.length()));
    copyBytes(fAuthPacket.virtualAddress(), frame, bytes);
    auto *frags = static_cast<uint8_t *>(fAuthFragments.virtualAddress());
    zeroBytes(frags, 16);
    Ath10kCore::writeLe32(frags, static_cast<uint32_t>(fAuthPacket.dmaAddress()));
    Ath10kCore::writeLe32(frags + 4, bytes);
    if (!fAuthPacket.syncForDevice() || !fAuthFragments.syncForDevice()) return false;

    uint8_t *cmd = static_cast<uint8_t *>(fAuthCommand.virtualAddress());
    zeroBytes(cmd, static_cast<size_t>(fAuthCommand.length()));
    const uint8_t sequence = fHttTxSequence++;
    fHttTxId = static_cast<uint16_t>((fHttTxId + 1) % 1056);
    if (!fHttTxId) fHttTxId = 1;
    cmd[0] = 1;
    cmd[1] = 0;
    cmd[5] = sequence;
    cmd[8] = 1;
    cmd[9] = 0x46; // data frame, pre-authorize EAPOL
    Ath10kCore::writeLe16(cmd + 10, 0x0c00); // TID 16, postponed
    Ath10kCore::writeLe16(cmd + 12, static_cast<uint16_t>(bytes));
    Ath10kCore::writeLe16(cmd + 14, fHttTxId);
    Ath10kCore::writeLe32(cmd + 16, static_cast<uint32_t>(fAuthFragments.dmaAddress()));
    Ath10kCore::writeLe32(cmd + 20, 0xffffu);
    const uint32_t prefetch = bytes < 50 ? bytes : 50;
    copyBytes(cmd + 24, frame, prefetch);
    const uint32_t commandBytes = 24 + ((prefetch + 3) & ~3u);
    Ath10kCore::writeLe16(cmd + 2, static_cast<uint16_t>(commandBytes - 8));
    if (!fAuthCommand.syncForDevice()) return false;

    const uint32_t base = ceBase(4);
    uint32_t slot = 0, read = 0;
    if (!read32(base + kCeSrcWriteIndex, slot) ||
        !read32(base + kCeCurrentSrcRead, read)) return false;
    if (slot >= kHttH2TSrcEntries || read != slot) return false;
    auto *ring = static_cast<CeDescriptor *>(fHttTxRing.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fAuthCommand.dmaAddress());
    ring[slot].nbytes = static_cast<uint16_t>(commandBytes);
    ring[slot].flags = 4;
    if (!fHttTxRing.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kHttH2TSrcEntries);
    uint32_t back = 0;
    if (!write32(base + kCeSrcWriteIndex, next) ||
        !read32(base + kCeSrcWriteIndex, back) || back != next) return false;
    bool done = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(base + kCeCurrentSrcRead, read)) break;
        if (read == next) { done = true; break; }
        IOSleep(10);
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagDataTxTag", tag);
        fPci->setProperty("Ath10kDiagDataTxDone", done);
        fPci->setProperty("Ath10kDiagDataTxBytes", bytes, 32);
    }
    return done;
}

bool Ath10kPciDevice::prepareWpa2(const Ath10kConnectRequest &request,
                                  const Ath10kCore::BssEntry &bss) {
    fPskValid = false;
    fSupplicant.reset();
    if (!bss.supportsWPA2) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2", "open");
        return true;
    }
    if (!request.password[0]) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2Error", "password-missing");
        return false;
    }
    if (!AthSecurity::deriveWpaPsk<Ath10kCore::KernelCrypto>(
            request.password, bss.ssid, bss.ssidLength, fPsk)) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2Error", "psk-derive");
        return false;
    }
    uint8_t snonce[32];
    if (!Ath10kCore::KernelCrypto::random(snonce, sizeof(snonce)) ||
        !fSupplicant.begin(fPsk, snonce, fWmiMac, bss.bssid.bytes,
                           bss.rsnIe, bss.rsnLength)) {
        Ath10kCore::zeroBytes(fPsk, sizeof(fPsk));
        if (fPci) fPci->setProperty("Ath10kDiagWpa2Error", "supplicant-begin");
        return false;
    }
    fPskValid = true;
    if (fPci) fPci->setProperty("Ath10kDiagWpa2", "ready");
    return true;
}

bool Ath10kPciDevice::authSend() {
    if (!fConnectReady) {
        if (fPci) fPci->setProperty("Ath10kDiagAuthError", "connect-not-ready");
        return false;
    }
    if (!prepareWmiRx()) return false;
    const auto *bss = selectTarget();
    if (!bss) {
        if (fPci) fPci->setProperty("Ath10kDiagAuthError", "no-target");
        return false;
    }
    uint8_t frame[32];
    zeroBytes(frame, sizeof(frame));
    frame[0] = 0xb0; // authentication，802.11 线上小端
    frame[1] = 0x00;
    for (uint32_t i = 0; i < 6; ++i) frame[4 + i] = bss->bssid.bytes[i];
    for (uint32_t i = 0; i < 6; ++i) frame[10 + i] = fWmiMac[i];
    for (uint32_t i = 0; i < 6; ++i) frame[16 + i] = bss->bssid.bytes[i];
    frame[22] = static_cast<uint8_t>((fMgmtSequence & 0x0fffu) << 4);
    frame[23] = static_cast<uint8_t>((fMgmtSequence & 0x0fffu) >> 4);
    ++fMgmtSequence;
    frame[24] = 0; // open system
    frame[26] = 1; // transaction 1
    fAuthOk = false;
    if (!sendHttManagement(frame, 30, "auth")) {
        if (fPci) fPci->setProperty("Ath10kDiagAuthError", "tx");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagAuthSsid", "ace13");
        fPci->setProperty("Ath10kDiagAuthTxDone", true);
    }
    return true;
}

bool Ath10kPciDevice::assocSend() {
    if (!fAuthOk) {
        if (fPci) fPci->setProperty("Ath10kDiagAssocError", "auth-not-ok");
        return false;
    }
    const auto *bss = selectTarget();
    if (!bss || !fRefConnState) {
        if (fPci) fPci->setProperty("Ath10kDiagAssocError", "no-target");
        return false;
    }
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    ref->stage = Ath10k::LinkStage::Assoc;
    ref->sequence = 0;
    ref->secure = bss->supportsWPA2;
    ref->groupCipher = ref->secure
        ? AthSecurity::wpa2GroupCipher(bss->rsnIe, bss->rsnLength) : 0;
    // 初版 assoc 先按 legacy 速率关联，避免 HT/VHT IE 未完整协商时被拒。
    ref->htEnabled = false;
    ref->vhtEnabled = false;
    ref->ap.wmmPresent = false;
    ref->wmmConfigured = false;
    ref->ap.capabilities = bss->capability;
    ref->ap.rateCount = bss->rateCount;
    copyBytes(ref->ap.rates, bss->rates, bss->rateCount);
    ref->ssidLength = bss->ssidLength;
    copyBytes(ref->ssid, bss->ssid, bss->ssidLength);
    uint8_t frame[256];
    const uint32_t length = Ath10k::buildStationManagement(frame, sizeof(frame), *ref);
    if (length >= 24) {
        frame[22] = static_cast<uint8_t>((fMgmtSequence & 0x0fffu) << 4);
        frame[23] = static_cast<uint8_t>((fMgmtSequence & 0x0fffu) >> 4);
        ++fMgmtSequence;
    }
    if (!length) {
        if (fPci) {
            fPci->setProperty("Ath10kDiagAssocError", "build");
            fPci->setProperty("Ath10kDiagAssocSecure", ref->secure);
            fPci->setProperty("Ath10kDiagAssocGroupCipher", ref->groupCipher, 8);
        }
        return false;
    }
    if (!prepareWmiRx() || !sendHttManagement(frame, length, "assoc")) {
        if (fPci) fPci->setProperty("Ath10kDiagAssocError", "tx");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagAssocTxDone", true);
        fPci->setProperty("Ath10kDiagAssocFrameBytes", length, 32);
    }
    return true;
}

bool Ath10kPciDevice::pollWmiMgmtAssoc(uint32_t &assocStatus, uint16_t &aid) {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!fWmiRing.allocated() || !fWmiRx.allocated()) return false;
    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    if (!fWmiRing.syncFromDevice()) return false;
    const uint16_t bytes = ring[fWmiSlot].nbytes;
    if (bytes < 12 || bytes > fWmiRx.length()) return false;
    if (!fWmiRx.syncFromDevice()) return false;
    const auto *raw = static_cast<const uint8_t *>(fWmiRx.virtualAddress());
    parseWmiCredits(raw, bytes);
    ++fAssocWmiEvents;
    if (fPci) {
        fPci->setProperty("Ath10kDiagAssocWmiEvents", fAssocWmiEvents, 32);
        char first[3 * 24 + 1];
        for (uint32_t k = 0; k < 24 && k < bytes; ++k)
            snprintf(first + 3 * k, 4, "%02x ", raw[k]);
        fPci->setProperty("Ath10kDiagAssocWmiFirst", first);
    }
    bool found = false;
    Header header{};
    if (parseHeader(raw, bytes, header) && header.endpoint == 2) {
        const uint32_t body = header.payloadLength - header.trailerLength;
        if (body >= 8) {
            const uint8_t *wmi = raw + kHeaderBytes;
            const uint32_t eventId = Ath10kCore::Wmi::read32(wmi) & 0x00ffffffu;
            if (eventId == 0x007001u) {
                uint32_t pos = 4, mgmtLen = 0, mgmtStatus = 0;
                const uint8_t *mgmt = nullptr;
                uint32_t mgmtBytes = 0;
                while (pos + 4 <= body) {
                    const uint16_t len = Ath10kCore::readLe16(wmi + pos);
                    const uint16_t tag = Ath10kCore::readLe16(wmi + pos + 2);
                    pos += 4;
                    if (len > body - pos) break;
                    if (tag == 44 && len >= 40) {
                        mgmtLen = Ath10kCore::readLe32(wmi + pos + 16);
                        mgmtStatus = Ath10kCore::readLe32(wmi + pos + 20);
                    } else if (tag == 17) {
                        mgmt = wmi + pos;
                        mgmtBytes = len;
                    }
                    pos += len;
                }
                if (mgmt && mgmtBytes >= 30 && mgmtLen >= 30) {
                    const uint8_t subtype = mgmt[0] & 0xf0;
                    if (subtype == 0x10) {
                        ++fAssocWmiAssocCount;
                        if (fPci) {
                            fPci->setProperty("Ath10kDiagAssocWmiAssocCount",
                                              fAssocWmiAssocCount, 32);
                            fPci->setProperty("Ath10kDiagAssocWmiMgmtStatus",
                                              mgmtStatus, 32);
                            fPci->setProperty("Ath10kDiagAssocWmiMgmtLen", mgmtLen, 32);
                        }
                        assocStatus = static_cast<uint32_t>(mgmt[26]) |
                                      (static_cast<uint32_t>(mgmt[27]) << 8);
                        aid = static_cast<uint16_t>(
                            (static_cast<uint32_t>(mgmt[28]) |
                             (static_cast<uint32_t>(mgmt[29]) << 8)) & 0x3fffu);
                        found = mgmtStatus == 0 && (mgmt[1] & 0x47) == 0;
                    } else if (subtype == 0x80) {
                        ++fAssocWmiBeaconCount;
                    } else {
                        ++fAssocWmiOtherCount;
                    }
                }
            }
        }
    }
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    fWmiSlot = ceRingNext(fWmiSlot, 128);
    zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
    if (!fWmiRx.syncForDevice()) return found;
    auto *desc = &ring[fWmiSlot];
    zeroBytes(desc, sizeof(*desc));
    desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
    desc->nbytes = 0;
    desc->flags = 0;
    if (!fWmiRing.syncForDevice()) return found;
    const uint32_t next = ceRingNext(fWmiSlot, 128);
    uint32_t back = 0;
    if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
        !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) return found;
    return found;
}

bool Ath10kPciDevice::assocWait() {
    uint32_t status = 0xffffffffu;
    uint16_t aid = 0;
    bool found = false;
    uint32_t attempts = 0;
    for (uint32_t attempt = 0; attempt < 3 && !found; ++attempt) {
        ++attempts;
        if (attempt) {
            IOSleep(30);
            if (!assocSend()) break;
        }
        for (uint32_t waited = 0; waited <= 3000 && !found; waited += 10) {
            if (pollWmiMgmtAssoc(status, aid)) { found = true; break; }
            IOSleep(10);
        }
    }
    if (fPci) fPci->setProperty("Ath10kDiagAssocAttempts", attempts, 32);
    // assoc response 也可能只出现在 HTT RX pool（与 auth 相同）。
    uint32_t poolDone = 0;
    if (!found && fHttRxPool.allocated() && fHttRxPool.syncFromDevice()) {
        const auto *pool = static_cast<const uint8_t *>(fHttRxPool.virtualAddress());
        const uint32_t poolBytes = static_cast<uint32_t>(fHttRxPool.length());
        const auto *target = selectTarget();
        for (uint32_t off = 0; off + 2048 <= poolBytes; off += 2048)
            if (Ath10kCore::readLe32(pool + off + 4) & 0x80000000u) ++poolDone;
        for (uint32_t off = 0; off + 30 <= poolBytes && !found; ++off) {
            if (pool[off] != 0x10 || pool[off + 1] != 0x00) continue;
            bool match = true;
            for (uint32_t i = 0; i < 6; ++i) {
                if (pool[off + 4 + i] != fWmiMac[i]) { match = false; break; }
            }
            if (!match) continue;
            if (target) {
                for (uint32_t i = 0; i < 6; ++i) {
                    if (pool[off + 10 + i] != target->bssid.bytes[i]) { match = false; break; }
                }
            }
            if (!match) continue;
            status = static_cast<uint32_t>(pool[off + 26]) |
                     (static_cast<uint32_t>(pool[off + 27]) << 8);
            aid = static_cast<uint16_t>(
                (static_cast<uint32_t>(pool[off + 28]) |
                 (static_cast<uint32_t>(pool[off + 29]) << 8)) & 0x3fffu);
            found = true;
        }
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagAssocPoolDone", poolDone, 32);
        fPci->setProperty("Ath10kDiagAssocWmiBeaconCount", fAssocWmiBeaconCount, 32);
        fPci->setProperty("Ath10kDiagAssocWmiAssocCount", fAssocWmiAssocCount, 32);
        fPci->setProperty("Ath10kDiagAssocWmiOtherCount", fAssocWmiOtherCount, 32);
        fPci->setProperty("Ath10kDiagAssocResponse", found);
        if (found) {
            fPci->setProperty("Ath10kDiagAssocStatus", status, 32);
            fPci->setProperty("Ath10kDiagAssocAid", aid, 16);
        } else {
            fPci->setProperty("Ath10kDiagAssocError", "response-timeout");
        }
    }
    if (found && status == 0 && fRefConnState) {
        auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
        ref->aid = aid;
        ref->assocReply = true;
        ref->stage = Ath10k::LinkStage::PeerAssoc;
    }
    return found && status == 0;
}

bool Ath10kPciDevice::peerAssocSend() {
    if (!fRefConnState) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerAssocError", "no-state");
        return false;
    }
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    ref->stage = Ath10k::LinkStage::PeerAssoc;
    ref->ap.wmmPresent = false;
    ref->wmmConfigured = false;
    ref->htEnabled = false;
    ref->vhtEnabled = false;
    ref->nss = 1;
    ref->peerSMPS = 255;
    ref->ap.rateCount = ref->ap.rateCount ? ref->ap.rateCount : 1;
    uint8_t frame[256];
    const uint32_t length = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, *ref);
    if (!length) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerAssocError", "build");
        return false;
    }
    if (!prepareWmiRx() || !prepareWmiTx() || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerAssocError", "tx");
        return false;
    }
    ref->stage = Ath10k::LinkStage::Authorize;
    if (fPci) {
        fPci->setProperty("Ath10kDiagPeerAssocTx", true);
        fPci->setProperty("Ath10kDiagPeerAssocBytes", length, 32);
    }
    return true;
}

bool Ath10kPciDevice::vdevUpSend() {
    if (!fRefConnState) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevUpError", "no-state");
        return false;
    }
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    ref->stage = Ath10k::LinkStage::Up;
    uint8_t frame[256];
    const uint32_t length = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, *ref);
    if (!length) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevUpError", "build");
        return false;
    }
    if (!prepareWmiRx() || !prepareWmiTx() || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevUpError", "tx");
        return false;
    }
    ref->vdevUp = true;
    if (fPci) {
        fPci->setProperty("Ath10kDiagVdevUpTx", true);
        fPci->setProperty("Ath10kDiagVdevUpBytes", length, 32);
    }
    return true;
}

bool Ath10kPciDevice::eapolScan() {
    if (!fHttRxPool.allocated()) {
        if (fPci) fPci->setProperty("Ath10kDiagEapolError", "pool-missing");
        return false;
    }
    if (!fHttRxPool.syncFromDevice()) return false;
    const auto *pool = static_cast<const uint8_t *>(fHttRxPool.virtualAddress());
    const uint32_t buffers = static_cast<uint32_t>(fHttRxPool.length()) / 2048;
    uint32_t done = 0, eapol = 0;
    char first[3 * 64 + 1];
    first[0] = 0;
    for (uint32_t i = 0; i < buffers; ++i) {
        const uint8_t *buf = pool + i * 2048u;
        if (!(Ath10kCore::readLe32(buf + 4) & 0x80000000u)) continue;
        ++done;
        for (uint32_t off = 0; off + 2 <= 2048; ++off) {
            if (buf[off] != 0x88 || buf[off + 1] != 0x8e) continue;
            ++eapol;
            if (!first[0]) {
                const uint32_t shown = 64;
                for (uint32_t k = 0; k < shown; ++k)
                    snprintf(first + 3 * k, 4, "%02x ", buf[off + k]);
            }
            break;
        }
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagEapolPoolDone", done, 32);
        fPci->setProperty("Ath10kDiagEapolCount", eapol, 32);
        if (first[0]) fPci->setProperty("Ath10kDiagEapolFirst", first);
    }
    return eapol != 0;
}

bool Ath10kPciDevice::extractEapol(uint8_t *out, size_t capacity,
                                   size_t &outLength) {
    outLength = 0;
    if (!out || !fHttRxPool.allocated()) return false;
    if (!fHttRxPool.syncFromDevice()) return false;
    auto *pool = static_cast<uint8_t *>(fHttRxPool.virtualAddress());
    const uint32_t buffers = static_cast<uint32_t>(fHttRxPool.length()) / 2048;
    const auto *bss = selectTarget();
    if (!bss) return false;
    auto same = [](const uint8_t *a, const uint8_t *b) {
        for (uint32_t i = 0; i < 6; ++i) if (a[i] != b[i]) return false;
        return true;
    };
    auto eapolAt = [&](uint8_t *buf, uint32_t off, const uint8_t *&eapol,
                       uint32_t &remain) -> bool {
        if (off + 32 > 2048) return false;
        const uint8_t *p = buf + off;
        const uint16_t fc = Ath10kCore::readLe16(p);
        if ((fc & 0x000cu) != 0x0008u) return false; // data frame
        // AP -> STA：FromDS=1, ToDS=0，DA 在 +4，SA/BSSID 在 +10/+16。
        if (!same(p + 4, fWmiMac) || !same(p + 10, bss->bssid.bytes) ||
            !same(p + 16, bss->bssid.bytes)) return false;
        const uint32_t header = (fc & 0x0080u) ? 26u : 24u;
        const uint8_t *llc = p + header;
        if (llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03 ||
            llc[3] != 0x00 || llc[4] != 0x00 || llc[5] != 0x00 ||
            llc[6] != 0x88 || llc[7] != 0x8e) return false;
        eapol = llc + 8;
        remain = 2048 - (off + header + 8);
        return remain >= 4;
    };
    for (uint32_t i = 0; i < buffers; ++i) {
        uint8_t *buf = pool + i * 2048u;
        if (!(Ath10kCore::readLe32(buf + 4) & 0x80000000u)) continue;
        const uint8_t *eapol = nullptr;
        uint32_t remain = 0;
        // 1) 已解封装的 Ethernet II 帧。
        if (buf[12] == 0x88 && buf[13] == 0x8e &&
            same(buf, fWmiMac) && same(buf + 6, bss->bssid.bytes)) {
            eapol = buf + 14;
            remain = 2048 - 14;
        }
        // 2) HTT RX 描述符 300 字节之后的 802.11 data 帧。
        if (!eapol && !eapolAt(buf, 300, eapol, remain)) eapol = nullptr;
        // 3) 兜底：在整块 buffer 中寻找带正确地址的 802.11 data 帧。
        if (!eapol) {
            for (uint32_t off = 0; off + 32 <= 2048; ++off) {
                if (eapolAt(buf, off, eapol, remain)) break;
            }
        }
        if (!eapol || remain < 4) continue;
        const uint32_t body = (static_cast<uint32_t>(eapol[2]) << 8) | eapol[3];
        const uint32_t total = 4 + body;
        if (total > remain || 14 + total > capacity) continue;
        // 入站 Ethernet 帧：DA=STA，SA=AP（supplicant 按此顺序校验）。
        copyBytes(out, fWmiMac, 6);
        copyBytes(out + 6, bss->bssid.bytes, 6);
        out[12] = 0x88;
        out[13] = 0x8e;
        copyBytes(out + 14, eapol, total);
        outLength = 14 + total;
        Ath10kCore::writeLe32(buf + 4, 0);
        OSSynchronizeIO();
        fHttRxPool.syncForDevice();
        return true;
    }
    return false;
}

bool Ath10kPciDevice::installWpaKey(bool group) {
    if (!fPskValid || !fRefConnState) return false;
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    const uint8_t *key = group ? fSupplicant.keys + 16 : fSupplicant.keys;
    const uint32_t keyLength = group
        ? (fSupplicant.keys[48] == AthSecurity::cipherTKIP ? 32u : 16u) : 16u;
    const uint32_t cipher = group ? fSupplicant.keys[48] : AthSecurity::cipherCCMP;
    const uint32_t index = group ? fSupplicant.keys[49] : 0;
    uint8_t frame[256];
    zeroBytes(frame, sizeof(frame));
    const uint32_t bytes = 112 + keyLength;
    frame[0] = 2;
    frame[1] = 1;
    Ath10kCore::writeLe16(frame + 2, static_cast<uint16_t>(bytes - 8));
    Ath10kCore::writeLe32(frame + 8, 0x5009);
    Ath10kCore::writeLe16(frame + 12, 92);
    Ath10kCore::writeLe16(frame + 14, 96);
    uint8_t *p = frame + 16;
    copyBytes(p + 4, ref->bssid, 6);
    Ath10kCore::writeLe32(p + 12, index);
    Ath10kCore::writeLe32(p + 16, group ? 1u : 0u);
    Ath10kCore::writeLe32(p + 20, cipher);
    Ath10kCore::writeLe32(p + 80, keyLength);
    if (group) copyBytes(p + 24, fSupplicant.keys + 50, 6);
    Ath10kCore::writeLe16(frame + 108, static_cast<uint16_t>(keyLength));
    Ath10kCore::writeLe16(frame + 110, 17);
    copyBytes(frame + 112, key, keyLength);
    if (!prepareWmiRx() || !prepareWmiTx() || !wmiSendFrame(frame, bytes)) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2KeyError", group ? "gtk-tx" : "ptk-tx");
        return false;
    }
    if (fPci) fPci->setProperty(group ? "Ath10kDiagWpa2Gtk" : "Ath10kDiagWpa2Ptk", true);
    return true;
}

bool Ath10kPciDevice::authorizePeer() {
    if (!fRefConnState) return false;
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    uint8_t frame[36];
    zeroBytes(frame, sizeof(frame));
    frame[0] = 2;
    frame[1] = 1;
    Ath10kCore::writeLe16(frame + 2, 28);
    Ath10kCore::writeLe32(frame + 8, 0x6004);
    Ath10kCore::writeLe16(frame + 12, 20);
    Ath10kCore::writeLe16(frame + 14, 100);
    uint8_t *p = frame + 16;
    copyBytes(p + 4, ref->bssid, 6);
    Ath10kCore::writeLe32(p + 12, 3);
    Ath10kCore::writeLe32(p + 16, 1);
    if (!prepareWmiRx() || !prepareWmiTx() || !wmiSendFrame(frame, sizeof(frame))) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2AuthorizeError", "tx");
        return false;
    }
    return true;
}

bool Ath10kPciDevice::wpa2Run() {
    if (!fPskValid) {
        if (fPci) fPci->setProperty("Ath10kDiagWpa2Error", "not-secure");
        return false;
    }
    // 用当前目标重新 begin，确保 local/ap/SNonce 与本次连接一致。
    if (const auto *target = selectTarget()) {
        uint8_t snonce[32];
        if (Ath10kCore::KernelCrypto::random(snonce, sizeof(snonce)) &&
            fSupplicant.begin(fPsk, snonce, fWmiMac, target->bssid.bytes,
                              target->rsnIe, target->rsnLength)) {
            if (fPci) fPci->setProperty("Ath10kDiagWpa2Reinit", true);
        }
    }
    if (fPci) fPci->setProperty("Ath10kDiagWpa2State",
                               fSupplicant.debugState(), 32);
    uint32_t frames = 0, replies = 0;
    for (uint32_t waited = 0; waited <= 6000; waited += 10) {
        uint8_t eth[512];
        size_t length = 0;
        if (!extractEapol(eth, sizeof(eth), length)) {
            IOSleep(10);
            continue;
        }
        ++frames;
        if (fPci) {
            char ethHex[3 * 64 + 1];
            const size_t shown = length < 64 ? length : 64;
            for (size_t k = 0; k < shown; ++k)
                snprintf(ethHex + 3 * k, 4, "%02x ", eth[k]);
            fPci->setProperty("Ath10kDiagWpa2EthFirst", ethHex);
            fPci->setProperty("Ath10kDiagWpa2EthLength", static_cast<uint32_t>(length), 32);
        }
        const auto result = fSupplicant.receive(eth, length);
        if (fPci) {
            fPci->setProperty("Ath10kDiagWpa2State",
                              fSupplicant.debugState(), 32);
            fPci->setProperty("Ath10kDiagWpa2Frames", frames, 32);
            fPci->setProperty("Ath10kDiagWpa2Result", static_cast<uint32_t>(result), 32);
            fPci->setProperty("Ath10kDiagWpa2SupplicantError", fSupplicant.error);
        }
        if (result == WpaSupplicant::Fatal) return false;
        if (result == WpaSupplicant::Reply ||
            result == WpaSupplicant::Keys ||
            result == WpaSupplicant::PairKeys ||
            result == WpaSupplicant::GroupKeys) {
            if (fSupplicant.outputLength) {
                ++replies;
                if (!sendHttEthernet(fSupplicant.output,
                                     static_cast<uint32_t>(fSupplicant.outputLength),
                                     result == WpaSupplicant::Reply ? "eapol-m2" : "eapol-m4"))
                    return false;
            }
            if (result == WpaSupplicant::Keys ||
                result == WpaSupplicant::PairKeys) {
                if (!installWpaKey(false) || !installWpaKey(true) ||
                    !authorizePeer()) return false;
                if (fPci) {
                    fPci->setProperty("Ath10kDiagWpa2Authorized", true);
                    fPci->setProperty("Ath10kDiagWpa2Replies", replies, 32);
                }
                return true;
            }
        }
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagWpa2Frames", frames, 32);
        fPci->setProperty("Ath10kDiagWpa2Replies", replies, 32);
        fPci->setProperty("Ath10kDiagWpa2Error", "timeout");
    }
    return false;
}

bool Ath10kPciDevice::cryptoTest() {
    uint8_t digest[20];
    const char key[] = "key";
    const char data[] = "The quick brown fox jumps over the lazy dog";
    const uint8_t expectedHmac[20] = {
        0xde,0x7c,0x9b,0x85,0xb8,0xb7,0x8a,0xa6,0xbc,0x8a,
        0x7a,0x36,0xf7,0x0a,0x90,0x70,0x1c,0x9d,0xb4,0xd9};
    const bool hmacOk = Ath10kCore::KernelCrypto::hmac(
        reinterpret_cast<const uint8_t *>(key), sizeof(key) - 1,
        reinterpret_cast<const uint8_t *>(data), sizeof(data) - 1, digest) &&
        !memcmp(digest, expectedHmac, sizeof(expectedHmac));
    uint8_t psk[32];
    const uint8_t expectedPsk[32] = {
        0xf4,0x2c,0x6f,0xc5,0x2d,0xf0,0xeb,0xef,0x9e,0xbb,0x4b,0x90,0xb3,0x8a,0x5f,0x90,
        0x2e,0x83,0xfe,0x1b,0x13,0x5a,0x70,0xe2,0x3a,0xed,0x76,0x2e,0x97,0x10,0xa1,0x2e};
    const bool pskOk = AthSecurity::deriveWpaPsk<Ath10kCore::KernelCrypto>(
        "password", reinterpret_cast<const uint8_t *>("IEEE"), 4, psk) &&
        !memcmp(psk, expectedPsk, sizeof(expectedPsk));
    Ath10kCore::zeroBytes(digest, sizeof(digest));
    Ath10kCore::zeroBytes(psk, sizeof(psk));
    if (fPci) {
        fPci->setProperty("Ath10kDiagCryptoHmacOk", hmacOk);
        fPci->setProperty("Ath10kDiagCryptoPskOk", pskOk);
    }
    return hmacOk && pskOk;
}

bool Ath10kPciDevice::pollWmiMgmtAuth(uint32_t &authStatus) {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!fWmiRing.allocated() || !fWmiRx.allocated()) return false;
    ++fAuthWmiPolls;
    if (fPci) fPci->setProperty("Ath10kDiagAuthWmiPolls", fAuthWmiPolls, 32);
    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    if (!fWmiRing.syncFromDevice()) return false;
    const uint16_t bytes = ring[fWmiSlot].nbytes;
    if (bytes < 12 || bytes > fWmiRx.length()) return false;
    ++fAuthWmiEvents;
    if (fPci) fPci->setProperty("Ath10kDiagAuthWmiEvents", fAuthWmiEvents, 32);
    if (!fWmiRx.syncFromDevice()) return false;
    const auto *raw = static_cast<const uint8_t *>(fWmiRx.virtualAddress());
    parseWmiCredits(raw, bytes);
    if (fPci) {
        fPci->setProperty("Ath10kDiagAuthWmiBytes", bytes, 16);
        char first[3 * 24 + 1];
        for (uint32_t k = 0; k < 24 && k < bytes; ++k)
            snprintf(first + 3 * k, 4, "%02x ", raw[k]);
        fPci->setProperty("Ath10kDiagAuthWmiFirst", first);
    }
    bool found = false;
    Header header{};
    if (parseHeader(raw, bytes, header) && header.endpoint == 2) {
        const uint32_t body = header.payloadLength - header.trailerLength;
        if (body >= 8) {
            const uint8_t *wmi = raw + kHeaderBytes;
            const uint32_t eventId = Ath10kCore::Wmi::read32(wmi) & 0x00ffffffu;
            if (eventId == 0x007001u) {
                uint32_t pos = 4, mgmtLen = 0, mgmtStatus = 0;
                const uint8_t *mgmt = nullptr;
                uint32_t mgmtBytes = 0;
                while (pos + 4 <= body) {
                    const uint16_t len = Ath10kCore::readLe16(wmi + pos);
                    const uint16_t tag = Ath10kCore::readLe16(wmi + pos + 2);
                    pos += 4;
                    if (len > body - pos) break;
                    if (tag == 44 && len >= 40) {
                        mgmtLen = Ath10kCore::readLe32(wmi + pos + 16);
                        mgmtStatus = Ath10kCore::readLe32(wmi + pos + 20);
                    } else if (tag == 17) {
                        mgmt = wmi + pos;
                        mgmtBytes = len;
                    }
                    pos += len;
                }
                if (mgmt && mgmtBytes >= 30 && mgmtLen >= 30) {
                    const uint8_t subtype = mgmt[0] & 0xf0;
                    if (subtype == 0xb0) {
                        ++fAuthWmiAuthCount;
                        if (fPci) {
                            fPci->setProperty("Ath10kDiagAuthWmiAuthCount",
                                              fAuthWmiAuthCount, 32);
                            fPci->setProperty("Ath10kDiagAuthWmiMgmtStatus",
                                              mgmtStatus, 32);
                            fPci->setProperty("Ath10kDiagAuthWmiMgmtLen", mgmtLen, 32);
                            char mgmtHex[3 * 32 + 1];
                            const uint32_t shown = mgmtBytes < 32 ? mgmtBytes : 32;
                            for (uint32_t k = 0; k < shown; ++k)
                                snprintf(mgmtHex + 3 * k, 4, "%02x ", mgmt[k]);
                            fPci->setProperty("Ath10kDiagAuthWmiMgmtFirst", mgmtHex);
                        }
                        if (mgmtStatus == 0 && (mgmt[1] & 0x47) == 0) {
                            authStatus = static_cast<uint32_t>(mgmt[28]) |
                                         (static_cast<uint32_t>(mgmt[29]) << 8);
                            fAuthOk = authStatus == 0;
                            found = true;
                        }
                    } else if (subtype == 0x80) {
                        ++fAuthWmiBeaconCount;
                    } else {
                        ++fAuthWmiOtherCount;
                    }
                }
            }
        }
    }
    // 消费并重新挂接 CE2，不能把 ring 停在当前槽。
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    fWmiSlot = ceRingNext(fWmiSlot, 128);
    zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
    if (!fWmiRx.syncForDevice()) return found;
    auto *desc = &ring[fWmiSlot];
    zeroBytes(desc, sizeof(*desc));
    desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
    desc->nbytes = 0;
    desc->flags = 0;
    if (!fWmiRing.syncForDevice()) return found;
    const uint32_t next = ceRingNext(fWmiSlot, 128);
    uint32_t back = 0;
    if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
        !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) return found;
    return found;
}

bool Ath10kPciDevice::authWait() {
    using namespace Ath10kCore::Reg;
    if (!fCe1Dst.allocated() || !fHttRxPool.allocated()) {
        if (fPci) fPci->setProperty("Ath10kDiagAuthError", "rx-not-setup");
        return false;
    }
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    const uint32_t slots = kCeHostConfig[1].dstEntries;
    const uint32_t poolBase = static_cast<uint32_t>(fHttRxPool.dmaAddress());
    bool found = false;
    uint32_t status = 0xffffffffu;
    uint32_t rxDescriptors = 0;
    uint32_t peerMapCount = 0;
    char firstBytes[3 * 32 + 1];
    firstBytes[0] = 0;
    uint32_t ce1ShortBytes = 0;
    char ce1ShortFirst[3 * 24 + 1];
    ce1ShortFirst[0] = 0;
    uint32_t attempts = 0;
    for (uint32_t attempt = 0; attempt < 3 && !found; ++attempt) {
      ++attempts;
      if (attempt) {
        if (fPci) fPci->setProperty("Ath10kDiagAuthAttempts", attempts, 32);
        IOSleep(30);
        if (!authSend()) break;
      }
      for (uint32_t waited = 0; waited <= 2000 && !found; waited += 10) {
        if (!found) found = pollWmiMgmtAuth(status);
        if (found) break;
        // CE1 可能先收到 HTC credit/HTT TX completion 短包；必须消费并
        // 重新挂接，否则它会占住唯一 armed 槽，auth response 无法到达。
        if (fRuntimeCe1Armed && fHtcRx.allocated()) {
            if (!fCe1Dst.syncFromDevice()) break;
            uint32_t checkSlot = fRuntimeRxSlot;
            uint16_t cbytes = ring[checkSlot].nbytes;
            if (cbytes == 0 && fRuntimeRxNext < slots) {
                cbytes = ring[fRuntimeRxNext].nbytes;
                checkSlot = fRuntimeRxNext;
            }
            if (cbytes >= 8 && cbytes <= fHtcRx.length()) {
                if (!fHtcRx.syncFromDevice()) break;
                const auto *raw = static_cast<const uint8_t *>(fHtcRx.virtualAddress());
                parseWmiCredits(raw, cbytes);
                ce1ShortBytes = cbytes;
                for (uint32_t k = 0; k < 24 && k < cbytes; ++k)
                    snprintf(ce1ShortFirst + 3 * k, 4, "%02x ", raw[k]);
                // HTT_MGMT_TX_COMPLETION: type 0x0e, tx id at +12, status at +16。
                if (cbytes >= 20 && raw[0] == 1 && raw[8] == 0x0e) {
                    const uint32_t txId = Ath10kCore::readLe32(raw + 12);
                    const uint32_t txStatus = Ath10kCore::readLe32(raw + 16);
                    if (fPci) {
                        fPci->setProperty("Ath10kDiagAuthTxId", txId, 32);
                        fPci->setProperty("Ath10kDiagAuthTxStatus", txStatus, 32);
                    }
                }
                if (cbytes < 24) {
                    ring[checkSlot].nbytes = 0;
                    OSSynchronizeIO();
                    fCe1Dst.syncForDevice();
                    if (!rearmRuntimeCe1()) break;
                }
            }
        }
        if (!fCe1Dst.syncFromDevice()) break;
        for (uint32_t i = 0; i < slots; ++i) {
            const uint16_t bytes = ring[i].nbytes;
            if (bytes < 24 || bytes > 2048) continue;
            ++rxDescriptors;
            if (rxDescriptors == 1) {
                const uint32_t address = ring[i].address;
                if (address >= poolBase && address - poolBase + 32 <= fHttRxPool.length()) {
                    const uint8_t *raw = static_cast<const uint8_t *>(fHttRxPool.virtualAddress()) +
                                         (address - poolBase);
                    for (uint32_t k = 0; k < 32; ++k) {
                        snprintf(firstBytes + 3 * k, 4, "%02x ", raw[k]);
                    }
                }
            }
            const uint32_t address = ring[i].address;
            if (address < poolBase || address - poolBase + bytes > fHttRxPool.length()) continue;
            const uint8_t *packet = static_cast<const uint8_t *>(fHttRxPool.virtualAddress()) +
                                    (address - poolBase);
            if (bytes >= 20 && packet[0] == 1 && packet[8] == 3) {
                ++peerMapCount;
            }
            for (uint32_t off = 0; off + 30 <= bytes; ++off) {
                if (packet[off] == 0xb0 && packet[off + 1] == 0x00) {
                    status = static_cast<uint32_t>(packet[off + 28]) |
                             (static_cast<uint32_t>(packet[off + 29]) << 8);
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
        if (!found) IOSleep(10);
      }
      // status 非 0 也是可重试的（AP 偶发 reject），不要直接终止。
      if (found && status != 0 && attempt + 1 < 3) {
        found = false;
        status = 0xffffffffu;
        continue;
      }
    }
    if (fPci) fPci->setProperty("Ath10kDiagAuthAttempts", attempts, 32);
    // HTT firmware may place RX frames through the HTT address ring, not the
    // CE1 descriptor nbytes field. Search the RX pool as a diagnostic fallback.
    uint32_t poolDone = 0;
    if (!found && fHttRxPool.allocated()) {
        const auto *pool = static_cast<const uint8_t *>(fHttRxPool.virtualAddress());
        const uint32_t poolBytes = static_cast<uint32_t>(fHttRxPool.length());
        if (!fHttRxPool.syncFromDevice()) {
            if (fPci) fPci->setProperty("Ath10kDiagAuthPoolSync", "failed");
        }
        for (uint32_t off = 0; off + 2048 <= poolBytes; off += 2048) {
            if (!(Ath10kCore::readLe32(pool + off + 4) & 0x80000000u)) continue;
            ++poolDone;
            // HTT T2H peer-map message: type 3 at byte 8, MAC at byte 12.
            if (pool[off + 8] == 3) {
                const auto *targetEntry = selectTarget();
                bool match = targetEntry != nullptr;
                if (targetEntry) {
                    for (uint32_t i = 0; i < 6; ++i) {
                        if (pool[off + 12 + i] != targetEntry->bssid.bytes[i]) {
                            match = false;
                            break;
                        }
                    }
                }
                if (match) ++peerMapCount;
            }
        }
        const auto *target = selectTarget();
        for (uint32_t off = 0; off + 30 <= poolBytes && !found; ++off) {
            if (pool[off] != 0xb0 || pool[off + 1] != 0x00) continue;
            if (target) {
                bool bssidMatch = true;
                for (uint32_t i = 0; i < 6; ++i) {
                    if (pool[off + 10 + i] != target->bssid.bytes[i]) { bssidMatch = false; break; }
                }
                if (!bssidMatch) continue;
            }
            status = static_cast<uint32_t>(pool[off + 28]) |
                     (static_cast<uint32_t>(pool[off + 29]) << 8);
            found = true;
        }
    }
    if (fPci) {
        uint32_t ce1Write = 0, ce1Read = 0, ce1Ctrl = 0;
        read32(ceBase(1) + kCeDstWriteIndex, ce1Write);
        read32(ceBase(1) + kCeCurrentDstRead, ce1Read);
        read32(ceBase(1) + kCeCtrl1, ce1Ctrl);
        fPci->setProperty("Ath10kDiagAuthCe1Write", ce1Write, 32);
        fPci->setProperty("Ath10kDiagAuthCe1Read", ce1Read, 32);
        fPci->setProperty("Ath10kDiagAuthCe1Ctrl1", ce1Ctrl, 32);
        fPci->setProperty("Ath10kDiagAuthResponse", found);
        fPci->setProperty("Ath10kDiagAuthRxDescriptors", rxDescriptors, 32);
        fPci->setProperty("Ath10kDiagAuthPoolDone", poolDone, 32);
        fPci->setProperty("Ath10kDiagAuthPeerMapCount", peerMapCount, 32);
        if (firstBytes[0]) fPci->setProperty("Ath10kDiagAuthRxFirstBytes", firstBytes);
        if (ce1ShortBytes) {
            fPci->setProperty("Ath10kDiagAuthCe1ShortBytes", ce1ShortBytes, 16);
            fPci->setProperty("Ath10kDiagAuthCe1ShortFirst", ce1ShortFirst);
        }
        fPci->setProperty("Ath10kDiagAuthWmiAuthCount", fAuthWmiAuthCount, 32);
        fPci->setProperty("Ath10kDiagAuthWmiBeaconCount", fAuthWmiBeaconCount, 32);
        fPci->setProperty("Ath10kDiagAuthWmiOtherCount", fAuthWmiOtherCount, 32);
        if (found) fPci->setProperty("Ath10kDiagAuthStatus", status, 32);
        if (!found) fPci->setProperty("Ath10kDiagAuthError", "response-timeout");
    }
    // auth 响应也可能从 HTT RX pool 的 fallback 路径找到，此处统一置位。
    fAuthOk = found && status == 0;
    return fAuthOk;
}

bool Ath10kPciDevice::waitPeerMap(uint32_t timeoutMs) {
    using namespace Ath10kCore::Reg;
    if (!fRuntimeCe1Armed || !fCe1Dst.allocated() || !fHtcRx.allocated()) return false;
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    uint32_t maxCe1Bytes = 0, maxCe2Bytes = 0, polls = 0, firstLength = 0;
    char firstBytes[3 * 32 + 1];
    firstBytes[0] = 0;
    for (uint32_t waited = 0; waited <= timeoutMs; waited += 10) {
        ++polls;
        if (!fCe1Dst.syncFromDevice()) break;
        uint16_t bytes = ring[fRuntimeRxSlot].nbytes;
        uint32_t checkSlot = fRuntimeRxSlot;
        if (bytes == 0 && fRuntimeRxNext < kCeHostConfig[1].dstEntries) {
            bytes = ring[fRuntimeRxNext].nbytes;
            checkSlot = fRuntimeRxNext;
        }
        if (bytes > maxCe1Bytes) maxCe1Bytes = bytes;
        if (bytes >= 8 && bytes <= fHtcRx.length()) {
            if (!fHtcRx.syncFromDevice()) break;
            const auto *raw = static_cast<const uint8_t *>(fHtcRx.virtualAddress());
            parseWmiCredits(raw, bytes);
            if (!firstBytes[0]) {
                firstLength = bytes < 32 ? bytes : 32;
                for (uint32_t k = 0; k < firstLength; ++k)
                    snprintf(firstBytes + 3 * k, 4, "%02x ", raw[k]);
            }
            // <20 字节是 HTC 控制/credit report；消费并重新挂接，避免
            // 同一个包反复占住 CE1 槽。
            if (bytes < 20) {
                ring[checkSlot].nbytes = 0;
                OSSynchronizeIO();
                fCe1Dst.syncForDevice();
                if (!rearmRuntimeCe1()) break;
                continue;
            }
        }
        if (bytes >= 20 && bytes <= fHtcRx.length()) {
            const auto peer = Ath10kCore::parseHttPeerMap(
                static_cast<const uint8_t *>(fHtcRx.virtualAddress()), bytes, 1);
            if (peer.valid) {
                fMappedPeerId = peer.peerId;
                if (fPci) {
                    fPci->setProperty("Ath10kDiagPeerMapped", true);
                    fPci->setProperty("Ath10kDiagPeerId", peer.peerId, 16);
                    fPci->setProperty("Ath10kDiagPeerVdev", peer.vdevId, 8);
                }
                ring[checkSlot].nbytes = 0;
                OSSynchronizeIO();
                fCe1Dst.syncForDevice();
                // peer-map 之后 firmware 会继续发送 auth/assoc 响应，必须
                // 立即把 CE1 的下一项重新挂上，否则后续响应丢失。
                rearmRuntimeCe1();
                return true;
            }
            ring[checkSlot].nbytes = 0;
            OSSynchronizeIO();
            fCe1Dst.syncForDevice();
            if (!rearmRuntimeCe1()) break;
        }
        // Some firmware revisions expose the peer-map on the CE2 WMI ring.
        if (fWmiRing.allocated() && fWmiRx.allocated()) {
            auto *wmiRing = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
            if (wmiRing[fWmiSlot].nbytes > maxCe2Bytes) maxCe2Bytes = wmiRing[fWmiSlot].nbytes;
            if (wmiRing[fWmiSlot].nbytes >= 20 &&
                wmiRing[fWmiSlot].nbytes <= fWmiRx.length() &&
                fWmiRx.syncFromDevice()) {
                parseWmiCredits(static_cast<const uint8_t *>(fWmiRx.virtualAddress()),
                                wmiRing[fWmiSlot].nbytes);
                const auto peer = Ath10kCore::parseHttPeerMap(
                    static_cast<const uint8_t *>(fWmiRx.virtualAddress()),
                    wmiRing[fWmiSlot].nbytes, 1);
                if (peer.valid) {
                    fMappedPeerId = peer.peerId;
                    if (fPci) {
                        fPci->setProperty("Ath10kDiagPeerMapped", true);
                        fPci->setProperty("Ath10kDiagPeerId", peer.peerId, 16);
                        fPci->setProperty("Ath10kDiagPeerVdev", peer.vdevId, 8);
                    }
                    return true;
                }
            }
        }
        IOSleep(10);
    }
    if (fPci) {
        uint32_t ce1Write = 0, ce1Read = 0;
        read32(ceBase(1) + kCeDstWriteIndex, ce1Write);
        read32(ceBase(1) + kCeCurrentDstRead, ce1Read);
        fPci->setProperty("Ath10kDiagPeerMapped", false);
        fPci->setProperty("Ath10kDiagPeerWaitPolls", polls, 32);
        fPci->setProperty("Ath10kDiagPeerWaitCe1Max", maxCe1Bytes, 16);
        fPci->setProperty("Ath10kDiagPeerWaitCe2Max", maxCe2Bytes, 16);
        fPci->setProperty("Ath10kDiagPeerWaitCe1Write", ce1Write, 32);
        fPci->setProperty("Ath10kDiagPeerWaitCe1Read", ce1Read, 32);
        if (firstBytes[0]) {
            fPci->setProperty("Ath10kDiagPeerWaitFirst", firstBytes);
            fPci->setProperty("Ath10kDiagPeerWaitFirstLen", firstLength, 16);
        }
        fPci->setProperty("Ath10kDiagPeerError", "peer-map-timeout");
    }
    return false;
}

bool Ath10kPciDevice::peerCreate() {
    const Ath10kCore::BssEntry *bss = selectTarget();
    if (!bss || bss->bssid.isZero()) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerError", "no-bss");
        return false;
    }
    if (!prepareWmiTx()) return false;
    if (!fRefConnState) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerError", "no-ref-state");
        return false;
    }
    auto *ref = static_cast<Ath10k::ConnectionState *>(fRefConnState);
    for (uint32_t i = 0; i < 6; ++i) ref->bssid[i] = bss->bssid.bytes[i];
    ref->stage = Ath10k::LinkStage::Peer;
    uint8_t frame[256];
    const uint32_t length = Ath10k::buildConnectionWMI(frame, sizeof(frame), 2, *ref);
    if (!length || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagPeerError", "build-or-tx");
        return false;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagPeerCreateTx", true);
        fPci->setProperty("Ath10kDiagPeerBssid0", bss->bssid.bytes[0], 8);
        fPci->setProperty("Ath10kDiagPeerBssid1", bss->bssid.bytes[1], 8);
        fPci->setProperty("Ath10kDiagPeerBssid2", bss->bssid.bytes[2], 8);
        fPci->setProperty("Ath10kDiagPeerBssid3", bss->bssid.bytes[3], 8);
        fPci->setProperty("Ath10kDiagPeerBssid4", bss->bssid.bytes[4], 8);
        fPci->setProperty("Ath10kDiagPeerBssid5", bss->bssid.bytes[5], 8);
    }
    return waitPeerMap(5000);
}

IOReturn Ath10kPciDevice::runLiveConnect(const Ath10kConnectRequest &request,
                                          uint64_t &result) {
    result = 0;
    fConnectReady = false;
    // connect 自行保证运行时前置链路已完成（幂等），避免调用方忘记先执行
    // prepare 时在缺少 VDEV/HTT 状态的情况下发 peer-create。
    if (!prepareLiveState()) {
        if (fPci) fPci->setProperty("Ath10kDiagConnectStage", "prepare-failed");
        result = 6;
        return kIOReturnSuccess;
    }
    char ssid[33];
    uint32_t ssidLength = 0;
    while (ssidLength < 32 && request.ssid[ssidLength]) {
        ssid[ssidLength] = request.ssid[ssidLength];
        ++ssidLength;
    }
    ssid[ssidLength] = 0;
    if (ssidLength == 0) return kIOReturnBadArgument;
    if (fPci) {
        fPci->setProperty("Ath10kDiagConnectSsid", ssid);
        fPci->setProperty("Ath10kDiagConnectStage", "lookup");
    }

    const Ath10kCore::BssEntry *match = nullptr;
    for (uint32_t i = 0; i < fScanCache.size(); ++i) {
        const auto *entry = fScanCache.at(i);
        if (!entry || entry->ssidLength != ssidLength) continue;
        bool same = true;
        for (uint32_t j = 0; j < ssidLength; ++j) {
            const uint8_t a = entry->ssid[j];
            const uint8_t b = static_cast<uint8_t>(ssid[j]);
            const uint8_t al = (a >= 'A' && a <= 'Z') ? a + 32 : a;
            const uint8_t bl = (b >= 'A' && b <= 'Z') ? b + 32 : b;
            if (al != bl) { same = false; break; }
        }
        if (same) { match = entry; break; }
    }
    if (!match) {
        // The caller asked for a named AP; perform bounded internal scans to
        // obtain BSSID/channel. Phone hotspots may miss the first scan window.
        for (uint32_t attempt = 0; attempt < 3 && !match; ++attempt) {
            if (!wmiScan()) {
                if (fPci) fPci->setProperty("Ath10kDiagConnectStage", "scan-failed");
                result = 2;
                return kIOReturnSuccess;
            }
            for (uint32_t i = 0; i < fScanCache.size() && !match; ++i) {
                const auto *entry = fScanCache.at(i);
                if (!entry || entry->ssidLength != ssidLength) continue;
                bool same = true;
                for (uint32_t j = 0; j < ssidLength; ++j) {
                    const uint8_t a = entry->ssid[j];
                    const uint8_t b = static_cast<uint8_t>(ssid[j]);
                    const uint8_t al = (a >= 'A' && a <= 'Z') ? a + 32 : a;
                    const uint8_t bl = (b >= 'A' && b <= 'Z') ? b + 32 : b;
                    if (al != bl) { same = false; break; }
                }
                if (same) match = entry;
            }
            if (fPci) fPci->setProperty("Ath10kDiagConnectScanAttempt", attempt + 1, 32);
            if (!match) IOSleep(500);
        }
    }
    if (!match) {
        if (fPci) fPci->setProperty("Ath10kDiagConnectStage", "bss-not-found");
        result = 2;
        return kIOReturnSuccess;
    }
    for (uint32_t i = 0; i < fScanCache.size(); ++i) {
        const auto *entry = fScanCache.at(i);
        if (entry && entry->bssid.equals(match->bssid)) {
            fTargetIndex = i;
            fTargetSet = true;
            break;
        }
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagTargetChannel", match->channel, 32);
        fPci->setProperty("Ath10kDiagTargetRxChannel", match->rxChannel, 32);
        fPci->setProperty("Ath10kDiagTargetCenterChannel", match->centerChannel, 32);
        fPci->setProperty("Ath10kDiagTargetCapability", match->capability, 16);
        fPci->setProperty("Ath10kDiagTargetRsnLength", match->rsnLength, 16);
        fPci->setProperty("Ath10kDiagTargetWpa2", match->supportsWPA2);
        fPci->setProperty("Ath10kDiagTargetHt", match->htCap[0] != 0);
        fPci->setProperty("Ath10kDiagTargetVht", match->vhtCap[0] != 0);
        char rsn[3 * 32 + 1];
        const uint32_t rsnShown = match->rsnLength < 32 ? match->rsnLength : 32;
        for (uint32_t i = 0; i < rsnShown; ++i)
            snprintf(rsn + 3 * i, 4, "%02x ", match->rsnIe[i]);
        if (rsnShown) fPci->setProperty("Ath10kDiagTargetRsn", rsn);
    }
    if (!prepareWpa2(request, *match)) {
        if (fPci) fPci->setProperty("Ath10kDiagConnectStage", "wpa2-setup-failed");
        result = 7;
        return kIOReturnSuccess;
    }
    if (!fM3.begin(*match)) {
        if (fPci) fPci->setProperty("Ath10kDiagConnectStage", fM3.stageName());
        result = 2;
        return kIOReturnSuccess;
    }
    if (fPci) fPci->setProperty("Ath10kDiagConnectStage", fM3.stageName());
    if (!vdevCreate() || !fM3.onVdevCreated()) { result = 3; fM3.fail("vdev-create"); return kIOReturnSuccess; }
    if (fPci) fPci->setProperty("Ath10kDiagConnectStage", fM3.stageName());
    if (!vdevStart()) { fM3.fail("vdev-start"); result = 4; return kIOReturnSuccess; }
    if (!fM3.onVdevStarted(0)) { result = 4; return kIOReturnSuccess; }
    if (fPci) fPci->setProperty("Ath10kDiagConnectStage", fM3.stageName());
    if (!fM3.onPeerCreated()) { result = 5; return kIOReturnSuccess; }
    fMappedPeerId = 0xffff;
    if (!peerCreate()) { fM3.fail("peer-map-timeout"); result = 5; return kIOReturnSuccess; }
    // peerCreate only succeeds after waitPeerMap, so the map stage is complete.
    if (!fM3.onPeerMapped(fMappedPeerId, 0, match->bssid)) {
        fM3.fail("peer-map-state");
        result = 5;
        return kIOReturnSuccess;
    }
    if (fPci) fPci->setProperty("Ath10kDiagConnectStage", "auth-pending");
    // Auth/assoc + WPA2 4-way handshake is the next implementation step.
    fConnectReady = true;
    if (fPci) fPci->setProperty("Ath10kDiagM3Stage", fM3.stageName());
    result = 1;
    return kIOReturnSuccess;
}

bool Ath10kPciDevice::vdevCreate() {
    if (fVdevCreated) return true;
    if (!fWmiReady || !prepareWmiTx() || !prepareWmiRx()) return false;
    uint8_t frame[64];
    // Match Ath10kMac's validated VDEV_CREATE sequence (5).
    const uint32_t length = Ath10kCore::Wmi::buildVdevCreate(
        frame, sizeof(frame), 2, 5, Ath10kCore::macFrom(fWmiMac));
    if (!length) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevError", "build");
        return false;
    }
    if (!wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagVdevError", "tx");
        return false;
    }
    fVdevCreated = true;
    if (fPci) {
        fPci->setProperty("Ath10kDiagVdevCreateTx", true);
        fPci->setProperty("Ath10kDiagVdevMac0", fWmiMac[0], 8);
        fPci->setProperty("Ath10kDiagVdevMac1", fWmiMac[1], 8);
        fPci->setProperty("Ath10kDiagVdevMac2", fWmiMac[2], 8);
        fPci->setProperty("Ath10kDiagVdevMac3", fWmiMac[3], 8);
        fPci->setProperty("Ath10kDiagVdevMac4", fWmiMac[4], 8);
        fPci->setProperty("Ath10kDiagVdevMac5", fWmiMac[5], 8);
    }
    return true;
}

bool Ath10kPciDevice::armRuntimeCe1() {
    using namespace Ath10kCore::Reg;
    if (!fHtcRx.allocated() &&
        !fHtcRx.allocate(Ath10kCore::Htc::kReadyBufferBytes, kCeRingAlign,
                         fMapper, DmaBuffer::Role::Payload))
        return false;
    const uint32_t ce1 = ceBase(1);
    uint32_t slot = 0, read = 0;
    if (!read32(ce1 + kCeDstWriteIndex, slot) ||
        !read32(ce1 + kCeCurrentDstRead, read)) return false;
    if (slot >= kCeHostConfig[1].dstEntries || read != slot) return false;
    zeroBytes(fHtcRx.virtualAddress(), static_cast<size_t>(fHtcRx.length()));
    if (!fHtcRx.syncForDevice()) return false;
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fHtcRx.dmaAddress());
    ring[slot].nbytes = 0;
    ring[slot].flags = 0;
    if (!fCe1Dst.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kCeHostConfig[1].dstEntries);
    uint32_t back = 0;
    if (!write32(ce1 + kCeDstWriteIndex, next) ||
        !read32(ce1 + kCeDstWriteIndex, back) || back != next) return false;
    fRuntimeRxSlot = slot;
    fRuntimeRxNext = next;
    fRuntimeCe1Armed = true;
    if (fPci) {
        fPci->setProperty("Ath10kDiagRuntimeRxSlot", slot, 32);
        fPci->setProperty("Ath10kDiagRuntimeRxNext", next, 32);
    }
    return true;
}

bool Ath10kPciDevice::rearmRuntimeCe1() {
    using namespace Ath10kCore::Reg;
    if (!fCe1Dst.allocated() || !fHtcRx.allocated()) return false;
    const uint32_t ce1 = ceBase(1);
    uint32_t slot = 0;
    if (!read32(ce1 + kCeDstWriteIndex, slot) ||
        slot >= kCeHostConfig[1].dstEntries) return false;
    zeroBytes(fHtcRx.virtualAddress(), static_cast<size_t>(fHtcRx.length()));
    if (!fHtcRx.syncForDevice()) return false;
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    zeroBytes(&ring[slot], sizeof(CeDescriptor));
    ring[slot].address = static_cast<uint32_t>(fHtcRx.dmaAddress());
    ring[slot].nbytes = 0;
    ring[slot].flags = 0;
    if (!fCe1Dst.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kCeHostConfig[1].dstEntries);
    uint32_t back = 0;
    if (!write32(ce1 + kCeDstWriteIndex, next) ||
        !read32(ce1 + kCeDstWriteIndex, back) || back != next) return false;
    fRuntimeRxSlot = slot;
    fRuntimeRxNext = next;
    fRuntimeCe1Armed = true;
    if (fPci) {
        fPci->setProperty("Ath10kDiagRuntimeRxSlot", slot, 32);
        fPci->setProperty("Ath10kDiagRuntimeRxNext", next, 32);
    }
    return true;
}

bool Ath10kPciDevice::drainRuntimeCe1Credits(uint32_t timeoutMs) {
    using namespace Ath10kCore::Reg;
    if (!fCe1Dst.allocated() || !fHtcRx.allocated()) return false;
    auto *ring = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    uint32_t polls = 0, seenBytes = 0;
    char firstHex[3 * 24 + 1];
    firstHex[0] = 0;
    for (uint32_t waited = 0; waited <= timeoutMs; waited += 5) {
        ++polls;
        if (!fCe1Dst.syncFromDevice()) return false;
        const uint32_t slots[2] = {fRuntimeRxSlot, fRuntimeRxNext};
        for (uint32_t s = 0; s < 2; ++s) {
            const uint32_t slot = slots[s];
            if (slot >= kCeHostConfig[1].dstEntries) continue;
            const uint16_t bytes = ring[slot].nbytes;
            if (bytes < 8 || bytes > fHtcRx.length()) continue;
            if (!fHtcRx.syncFromDevice()) return false;
            const auto *raw = static_cast<const uint8_t *>(fHtcRx.virtualAddress());
            if (!firstHex[0]) {
                seenBytes = bytes < 24 ? bytes : 24;
                for (uint32_t k = 0; k < seenBytes; ++k)
                    snprintf(firstHex + 3 * k, 4, "%02x ", raw[k]);
            }
            parseWmiCredits(raw, bytes);
            if (fPci) {
                fPci->setProperty("Ath10kDiagCe1DrainBytes", bytes, 16);
                fPci->setProperty("Ath10kDiagCe1DrainFirst", firstHex);
                fPci->setProperty("Ath10kDiagCe1DrainCredits", fWmiCredits, 16);
            }
            // 不要在这里吞掉 peer-map；留给 waitPeerMap 解析。
            if (bytes >= 20 && raw[0] == 1 && raw[8] == 3) return true;
            ring[slot].nbytes = 0;
            OSSynchronizeIO();
            fCe1Dst.syncForDevice();
            if (!rearmRuntimeCe1()) return false;
            return true;
        }
        IOSleep(5);
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagCe1DrainPolls", polls, 32);
        fPci->setProperty("Ath10kDiagCe1DrainBytes", seenBytes, 16);
        if (firstHex[0]) fPci->setProperty("Ath10kDiagCe1DrainFirst", firstHex);
    }
    return false;
}

bool Ath10kPciDevice::runtimeWarmup() {
    if (fRuntimeWarmupDone) return true;
    if (!fWmiReady || !prepareWmiRx() || !prepareWmiTx()) {
        if (fPci) fPci->setProperty("Ath10kDiagWarmupError", "prerequisite");
        return false;
    }
    // 参考实现：临时 VDEV create -> delete -> ECHO 屏障。QCA9377 固件在
    // 首次真正 VDEV 操作前需要这一轮状态初始化，否则 PEER_CREATE 可能
    // transport 成功但不产生 HTT peer-map。
    uint8_t frame[64];
    uint32_t length = Ath10kCore::Wmi::buildVdevCreate(
        frame, sizeof(frame), 2, 2, Ath10kCore::macFrom(fWmiMac));
    if (!length || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagWarmupError", "temp-create");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagWarmupCreate", true);
    drainRuntimeCe1Credits(100);
    IOSleep(20);
    length = Ath10kCore::Wmi::buildVdevDelete(frame, sizeof(frame), 2, 3, 0);
    if (!length || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagWarmupError", "temp-delete");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagWarmupDelete", true);
    drainRuntimeCe1Credits(100);
    IOSleep(20);
    if (!wmiEcho()) {
        if (fPci) fPci->setProperty("Ath10kDiagWarmupError", "echo");
        return false;
    }
    fRuntimeWarmupDone = true;
    if (fPci) fPci->setProperty("Ath10kDiagWarmup", "complete");
    return true;
}

bool Ath10kPciDevice::prepareLiveState() {
    if (!fRuntimeCe1Armed && !armRuntimeCe1()) return false;
    if (fWmiInitDone && fRuntimeWarmupDone && fHttVersionDone &&
        fHttRxDone && fVdevCreated && fWmiRadioDone) return true;
    if (!fWmiInitDone && !wmiInit()) return false;
    if (!fRuntimeWarmupDone && !runtimeWarmup()) return false;
    if (!fHttVersionDone && !httVersion()) return false;
    if (!fHttRxDone && !httRxSetup()) return false;
    if (!fVdevCreated && !vdevCreate()) return false;
    if (!fWmiRadioDone && !wmiRadioSetup()) return false;
    return fWmiInitDone && fRuntimeWarmupDone && fHttVersionDone &&
           fHttRxDone && fVdevCreated && fWmiRadioDone;
}

bool Ath10kPciDevice::httVersion() {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (!fHttTxRing.allocated() &&
        !fHttTxRing.allocate(kHttH2TSrcEntries * kCeDescriptorSize, kCeRingAlign,
                             fMapper, DmaBuffer::Role::Ring)) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "tx-ring-alloc");
        return false;
    }
    if (!fHttTxBuffer.allocated() &&
        !fHttTxBuffer.allocate(64, kCeRingAlign, fMapper, DmaBuffer::Role::Payload)) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "tx-buffer-alloc");
        return false;
    }
    zeroBytes(fHttTxRing.virtualAddress(), static_cast<size_t>(fHttTxRing.length()));
    if (!fHttTxRing.syncForDevice()) return false;
    const uint32_t httBase = ceBase(4);
    uint32_t ctrl1 = 0;
    if (!read32(httBase + kCeCtrl1, ctrl1)) return false;
    ctrl1 &= ~(kCeCtrl1DmaxMask | kCeCtrl1SrcByteSwapMask);
    ctrl1 |= (256u & kCeCtrl1DmaxMask);
    if (!write32(httBase + kCeSrcRingBaseLo, static_cast<uint32_t>(fHttTxRing.dmaAddress())) ||
        !write32(httBase + kCeSrcRingSize, kHttH2TSrcEntries) ||
        !write32(httBase + kCeCtrl1, ctrl1) ||
        !write32(httBase + kCeSrcWatermark, watermarkValue(0, kHttH2TSrcEntries)))
        return false;
    uint32_t slot = 0, read = 0;
    if (!read32(httBase + kCeSrcWriteIndex, slot) ||
        !read32(httBase + kCeCurrentSrcRead, read)) return false;
    if (slot >= kHttH2TSrcEntries || read != slot) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "tx-ring-not-idle");
        return false;
    }

    // Arm CE1 for the HTT VERSION response.
    if (!fHtcRx.allocated() &&
        !fHtcRx.allocate(Ath10kCore::Htc::kReadyBufferBytes, kCeRingAlign, fMapper, DmaBuffer::Role::Payload))
        return false;
    const uint32_t ce1 = ceBase(1);
    uint32_t rxSlot = 0, rxRead = 0;
    if (!read32(ce1 + kCeDstWriteIndex, rxSlot) ||
        !read32(ce1 + kCeCurrentDstRead, rxRead)) return false;
    if (rxSlot >= kCeHostConfig[1].dstEntries || rxRead != rxSlot) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "rx-ring-not-idle");
        return false;
    }
    const uint32_t rxNext = ceRingNext(rxSlot, kCeHostConfig[1].dstEntries);
    zeroBytes(fHtcRx.virtualAddress(), static_cast<size_t>(fHtcRx.length()));
    if (!fHtcRx.syncForDevice()) return false;
    auto *rxRing = static_cast<CeDescriptor *>(fCe1Dst.virtualAddress());
    zeroBytes(&rxRing[rxSlot], sizeof(CeDescriptor));
    rxRing[rxSlot].address = static_cast<uint32_t>(fHtcRx.dmaAddress());
    rxRing[rxSlot].nbytes = 0;
    rxRing[rxSlot].flags = 0;
    if (!fCe1Dst.syncForDevice()) return false;
    uint32_t value = 0;
    if (!write32(ce1 + kCeDstWriteIndex, rxNext) ||
        !read32(ce1 + kCeDstWriteIndex, value) || value != rxNext)
        return false;

    // HTT VERSION request: 12-byte HTC frame, endpoint 1, message type 0.
    uint8_t frame[12];
    zeroBytes(frame, sizeof(frame));
    frame[0] = 1;
    frame[1] = 0;
    frame[2] = 4;
    frame[5] = static_cast<uint8_t>(fHtcTxSeq++);
    frame[8] = 0;
    zeroBytes(fHttTxBuffer.virtualAddress(), static_cast<size_t>(fHttTxBuffer.length()));
    copyBytes(fHttTxBuffer.virtualAddress(), frame, sizeof(frame));
    if (!fHttTxBuffer.syncForDevice()) return false;
    const uint32_t next = ceRingNext(slot, kHttH2TSrcEntries);
    auto *txRing = static_cast<CeDescriptor *>(fHttTxRing.virtualAddress());
    zeroBytes(&txRing[slot], sizeof(CeDescriptor));
    txRing[slot].address = static_cast<uint32_t>(fHttTxBuffer.dmaAddress());
    txRing[slot].nbytes = sizeof(frame);
    txRing[slot].flags = 4; // HTT endpoint 1
    if (!fHttTxRing.syncForDevice()) return false;
    if (!write32(httBase + kCeSrcWriteIndex, next) ||
        !read32(httBase + kCeSrcWriteIndex, value) || value != next) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "tx-doorbell");
        return false;
    }
    bool txDone = false;
    for (uint32_t waited = 0; waited <= 3000; waited += 10) {
        if (!read32(httBase + kCeCurrentSrcRead, read)) break;
        if (read == next) { txDone = true; break; }
        IOSleep(10);
    }
    if (fPci) fPci->setProperty("Ath10kDiagHttTxDone", txDone);
    if (!txDone) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "tx-timeout");
        return false;
    }
    uint16_t bytes = 0;
    bool versionFound = false;
    uint32_t currentSlot = rxSlot;
    for (uint32_t attempt = 0; attempt < 8; ++attempt) {
        bool done = false;
        for (uint32_t waited = 0; waited <= 3000; waited += 10) {
            if (!fCe1Dst.syncFromDevice()) break;
            bytes = rxRing[currentSlot].nbytes;
            if (bytes != 0) { done = true; break; }
            IOSleep(10);
        }
        if (fPci) {
            fPci->setProperty("Ath10kDiagHttRxBytes", bytes, 16);
            fPci->setProperty("Ath10kDiagHttRxDone", done);
            fPci->setProperty("Ath10kDiagHttRxAttempt", attempt, 32);
        }
        if (!done || bytes < 12 || bytes > kReadyBufferBytes) break;
        if (!fHtcRx.syncFromDevice()) break;
        const auto *response = static_cast<const uint8_t *>(fHtcRx.virtualAddress());
        parseWmiCredits(response, bytes);
        if (fPci) {
            for (uint32_t i = 0; i < 16 && i < bytes; ++i) {
                char key[40];
                snprintf(key, sizeof(key), "Ath10kDiagHttByte%u", i);
                fPci->setProperty(key, response[i], 8);
            }
        }
        Header header{};
        if (!parseHeader(response, bytes, header)) break;
        if (header.endpoint == 1 && response[8] == 0) {
            if (fPci) {
                fPci->setProperty("Ath10kDiagHttVersionOk", true);
                fPci->setProperty("Ath10kDiagHttMajor", response[10], 8);
                fPci->setProperty("Ath10kDiagHttMinor", response[9], 8);
            }
            versionFound = true;
            break;
        }
        // A pending HTC credit/control packet can precede HTT VERSION.
        rxRing[currentSlot].nbytes = 0;
        OSSynchronizeIO();
        fCe1Dst.syncFromDevice();
        currentSlot = ceRingNext(currentSlot, kCeHostConfig[1].dstEntries);
        zeroBytes(fHtcRx.virtualAddress(), static_cast<size_t>(fHtcRx.length()));
        if (!fHtcRx.syncForDevice()) break;
        auto *nextRx = &rxRing[currentSlot];
        zeroBytes(nextRx, sizeof(*nextRx));
        nextRx->address = static_cast<uint32_t>(fHtcRx.dmaAddress());
        nextRx->nbytes = 0;
        nextRx->flags = 0;
        if (!fCe1Dst.syncForDevice()) break;
        uint32_t nextIndex = ceRingNext(currentSlot, kCeHostConfig[1].dstEntries);
        uint32_t back = 0;
        if (!write32(ce1 + kCeDstWriteIndex, nextIndex) ||
            !read32(ce1 + kCeDstWriteIndex, back) || back != nextIndex) break;
    }
    if (!versionFound) {
        if (fPci) fPci->setProperty("Ath10kDiagHttError", "version-not-found");
        return false;
    }
    rxRing[currentSlot].nbytes = 0;
    OSSynchronizeIO();
    fCe1Dst.syncForDevice();
    fHttVersionDone = true;
    return true;
}

bool Ath10kPciDevice::wmiEcho() {
    using namespace Ath10kCore::Reg;
    using namespace Ath10kCore::Htc;
    if (fPci) fPci->setProperty("Ath10kDiagEchoStage", "enter");
    if (!fWmiReady || !prepareWmiRx()) return false;
    uint8_t frame[32];
    const uint8_t sequence = fHtcTxSeq++;
    const uint32_t length = Ath10kCore::Wmi::buildEcho(
        frame, sizeof(frame), 2, sequence, 0x41544831u);
    if (!length) return false;
    if (!prepareWmiTx() || !wmiSendFrame(frame, length)) {
        if (fPci) fPci->setProperty("Ath10kDiagEchoStage", "htc-tx-failed");
        return false;
    }
    if (fPci) fPci->setProperty("Ath10kDiagEchoStage", "tx-done");

    auto *ring = static_cast<CeDescriptor *>(fWmiRing.virtualAddress());
    bool found = false;
    uint32_t eventId = 0, events = 0;
    for (uint32_t waited = 0; waited <= 3000 && !found; waited += 10) {
        if (!fWmiRing.syncFromDevice()) break;
        const uint16_t bytes = ring[fWmiSlot].nbytes;
        if (bytes == 0) { IOSleep(10); continue; }
        if (bytes > fWmiRx.length() || !fWmiRx.syncFromDevice()) break;
        const auto *raw = static_cast<const uint8_t *>(fWmiRx.virtualAddress());
        parseWmiCredits(raw, bytes);
        Header header{};
        if (parseHeader(raw, bytes, header) && header.endpoint == 2 &&
            header.payloadLength - header.trailerLength >= 4) {
            eventId = Ath10kCore::Wmi::read32(raw + kHeaderBytes) & 0x00ffffffu;
            if (eventId == Ath10kCore::Wmi::kCmdEcho) {
                found = true;
                break;
            }
        }
        ++events;
        // 不是 ECHO 响应就先消费并重新挂接，不能因为先到的
        // VDEV_DELETE/credit/其他事件直接失败。
        ring[fWmiSlot].nbytes = 0;
        OSSynchronizeIO();
        fWmiRing.syncForDevice();
        fWmiSlot = ceRingNext(fWmiSlot, 128);
        zeroBytes(fWmiRx.virtualAddress(), static_cast<size_t>(fWmiRx.length()));
        if (!fWmiRx.syncForDevice()) break;
        auto *desc = &ring[fWmiSlot];
        zeroBytes(desc, sizeof(*desc));
        desc->address = static_cast<uint32_t>(fWmiRx.dmaAddress());
        desc->nbytes = 0;
        desc->flags = 0;
        if (!fWmiRing.syncForDevice()) break;
        const uint32_t next = ceRingNext(fWmiSlot, 128);
        uint32_t back = 0;
        if (!write32(ceBase(2) + kCeDstWriteIndex, next) ||
            !read32(ceBase(2) + kCeDstWriteIndex, back) || back != next) break;
    }
    if (fPci) {
        fPci->setProperty("Ath10kDiagEchoDone", found);
        fPci->setProperty("Ath10kDiagEchoEventId", eventId, 32);
        fPci->setProperty("Ath10kDiagEchoEvents", events, 32);
        fPci->setProperty("Ath10kDiagEchoOk", found);
    }
    if (!found) return false;
    ring[fWmiSlot].nbytes = 0;
    OSSynchronizeIO();
    fWmiRing.syncForDevice();
    return true;
}

IOReturn Ath10kPciDevice::runLiveCommand(uint32_t command, uint64_t &result) {
    result = 0;
    switch (command) {
    case 0:
        result = fWmiReady ? 1 : 0;
        return kIOReturnSuccess;
    case 1:
        result = wmiEcho() ? 1 : 0;
        return kIOReturnSuccess;
    case 2:
        result = wmiInit() ? 1 : 0;
        return kIOReturnSuccess;
    case 3:
        result = wmiScan() ? 1 : 0;
        return kIOReturnSuccess;
    case 4:
        result = httVersion() ? 1 : 0;
        return kIOReturnSuccess;
    case 5:
        result = httRxSetup() ? 1 : 0;
        return kIOReturnSuccess;
    case 6:
        result = prepareLiveState() ? 1 : 0;
        return kIOReturnSuccess;
    case 7:
        result = vdevCreate() ? 1 : 0;
        return kIOReturnSuccess;
    case 8:
        result = vdevStart() ? 1 : 0;
        return kIOReturnSuccess;
    case 9:
        result = peerCreate() ? 1 : 0;
        return kIOReturnSuccess;
    case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17:
        fTargetIndex = command - 10;
        fTargetSet = true;
        result = fScanCache.at(fTargetIndex) ? 1 : 0;
        if (fPci) fPci->setProperty("Ath10kDiagTargetIndex", fTargetIndex, 32);
        return kIOReturnSuccess;
    case 18:
        result = authSend() ? 1 : 0;
        return kIOReturnSuccess;
    case 19:
        result = authWait() ? 1 : 0;
        return kIOReturnSuccess;
    case 20:
        result = (assocSend() && assocWait()) ? 1 : 0;
        return kIOReturnSuccess;
    case 21:
        result = assocWait() ? 1 : 0;
        return kIOReturnSuccess;
    case 22:
        result = peerAssocSend() ? 1 : 0;
        return kIOReturnSuccess;
    case 23:
        result = vdevUpSend() ? 1 : 0;
        return kIOReturnSuccess;
    case 24:
        result = eapolScan() ? 1 : 0;
        return kIOReturnSuccess;
    case 25:
        result = wpa2Run() ? 1 : 0;
        return kIOReturnSuccess;
    case 26:
        result = cryptoTest() ? 1 : 0;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

bool Ath10kPciDevice::bmiUploadFirmware() {
#if ATH10K_BOOTPROBE_FIRMWARE
    FirmwareProfile profile{};
    if (!ath10kBuildPayloadProfile(profile)) {
        IOLog("Ath10kPciDevice: firmware payload profile invalid\n");
        return false;
    }
    uint8_t hostInterest[8];
    if (!bmiReadMemory(kHostInterestBoardDataAddress, hostInterest,
                       sizeof(hostInterest)) ||
        readLe32(hostInterest + 4) == 0) {
        IOLog("Ath10kPciDevice: firmware requires initialized board\n");
        return false;
    }

    PciBmiTransport transport(*this);
    BmiBoot boot(transport, profile);
    IOLog("Ath10kPciDevice: firmware upload begin bytes=%u segments=%u\n",
          profile.firmwareSize, profile.segmentCount);
    if (!boot.uploadFirmware()) {
        IOLog("Ath10kPciDevice: firmware upload failed: %s\n", boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    IOLog("Ath10kPciDevice: firmware upload written, verifying full image\n");
    uint32_t readbackBytes = 0;
    if (!boot.verifyFirmwareFull(readbackBytes)) {
        IOLog("Ath10kPciDevice: firmware full verify failed: %s\n", boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    setProperty("Ath10kBootProbeFirmwareReadbackBytes", readbackBytes, 32);
    // Ath10kMac runFirmwareBootTest: finish host-interest before BMI_DONE/HTC.
    const uint32_t boardAddress = readLe32(hostInterest);
    if (!boot.finishBootHostInterest(profile.device, boardAddress)) {
        IOLog("Ath10kPciDevice: finish host-interest failed: %s\n", boot.lastError());
        fDmaQuarantine = true;
        return false;
    }
    IOLog("Ath10kPciDevice: firmware upload and final host-interest OK\n");
    return true;
#else
    return false;
#endif
}

void Ath10kPciDevice::traceEvent(const char *name) {
    if (!name || !*name) return;
    uint32_t nameLength = 0;
    while (name[nameLength]) ++nameLength;
    if (fTraceLength + nameLength + 2 >= sizeof(fTrace)) return;
    if (fTraceLength) fTrace[fTraceLength++] = ' ';
    for (uint32_t i = 0; i < nameLength; ++i) fTrace[fTraceLength++] = name[i];
    fTrace[fTraceLength] = '\0';
    setProperty("Ath10kBootProbeTrace", fTrace);
}

void Ath10kPciDevice::releaseBmiBuffers() {
    if (fDmaQuarantine) {
        IOLog("Ath10kPciDevice: DMA quarantine active, leaking BMI buffers\n");
        return;
    }
    IOLog("Ath10kPciDevice: releasing BMI DMA buffers\n");
    fCe0Src.release();
    fCe1Dst.release();
    fBmiRequest.release();
    fBmiResponse.release();
    if (fMapper) {
        fMapper->release();
        fMapper = nullptr;
    }
    fBmiPipesReady = false;
}
