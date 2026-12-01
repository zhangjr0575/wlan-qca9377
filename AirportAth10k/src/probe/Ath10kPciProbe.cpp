// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kPciProbe.hpp"
#include "Ath10kRegisters.hpp"

#include <IOKit/IOLib.h>

#define super IOService
OSDefineMetaClassAndStructors(Ath10kPciProbe, IOService);



IOService *Ath10kPciProbe::probe(IOService *provider, SInt32 *score) {
    super::probe(provider, score);
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;

    const UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = pci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = pci->configRead16(kIOPCIConfigSubSystemID);

    IOLog("Ath10kProbe: probe %04x:%04x subsystem %04x:%04x\n",
          vendor, device, subVendor, subDevice);

    if (vendor != 0x168c || device != 0x0042) return nullptr;
    if (subVendor != 0x144d || subDevice != 0x4133) {
        IOLog("Ath10kProbe: subsystem is not the validated Samsung 144d:4133; "
              "refusing to touch this board\n");
        return nullptr;
    }
    if (score) *score += 1000;
    return this;
}

bool Ath10kPciProbe::start(IOService *provider) {
    if (!super::start(provider)) return false;

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) {
        super::stop(provider);
        return false;
    }
    if (!fPci->open(this)) {
        IOLog("Ath10kProbe: open PCI provider failed\n");
        fPci = nullptr;
        super::stop(provider);
        return false;
    }

    // 只开 MEMORY，不开 BUS MASTER；诊断不发起任何 DMA。
    fPci->setMemoryEnable(true);

    if (!mapBar0()) {
        IOLog("Ath10kProbe: BAR0 map failed\n");
        fPci->close(this);
        fPci = nullptr;
        super::stop(provider);
        return false;
    }

    const UInt16 vendor = fPci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = fPci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = fPci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = fPci->configRead16(kIOPCIConfigSubSystemID);
    const UInt8 revision = fPci->configRead8(kIOPCIConfigRevisionID);

    const UInt32 chipId = read32(Ath10kCore::Reg::chipIdOffset());
    const UInt8 chipRevision = Ath10kCore::Reg::chipRevision(chipId);
    const UInt32 fwIndicator = read32(Ath10kCore::Reg::kFwIndicator);

    setProperty("Ath10kProbeVendor", vendor, 16);
    setProperty("Ath10kProbeDevice", device, 16);
    setProperty("Ath10kProbeSubsystemVendor", subVendor, 16);
    setProperty("Ath10kProbeSubsystem", subDevice, 16);
    setProperty("Ath10kProbeRevision", revision, 8);
    setProperty("Ath10kProbeBar0Length", static_cast<UInt64>(fBar0Length), 64);
    setProperty("Ath10kProbeChipId", chipId, 32);
    setProperty("Ath10kProbeChipRevision", chipRevision, 8);
    setProperty("Ath10kProbeFwIndicator", fwIndicator, 32);
    setProperty("Ath10kProbeCeWrapperBase", Ath10kCore::Reg::kCeWrapperBase, 32);

    // 只读快照 CE0–CE7 的 ring 寄存器。启动前这些值可能为 0 或固件遗留值。
    for (UInt32 ce = 0; ce < 8; ++ce) {
        const UInt32 base = Ath10kCore::Reg::ceBase(ce);
        char key[40];
        snprintf(key, sizeof(key), "Ath10kProbeCE%uSrcBase", ce);
        setProperty(key, read32(base + Ath10kCore::Reg::kCeSrcRingBaseLo), 32);
        snprintf(key, sizeof(key), "Ath10kProbeCE%uSrcSize", ce);
        setProperty(key, read32(base + Ath10kCore::Reg::kCeSrcRingSize), 32);
        snprintf(key, sizeof(key), "Ath10kProbeCE%uDstBase", ce);
        setProperty(key, read32(base + Ath10kCore::Reg::kCeDstRingBaseLo), 32);
        snprintf(key, sizeof(key), "Ath10kProbeCE%uDstSize", ce);
        setProperty(key, read32(base + Ath10kCore::Reg::kCeDstRingSize), 32);
    }

    IOLog("Ath10kProbe: chipId=0x%08x revision=%u fw-indicator=0x%08x BAR0=0x%llx\n",
          chipId, chipRevision, fwIndicator,
          static_cast<unsigned long long>(fBar0Length));
    if (chipRevision != 1) {
        IOLog("Ath10kProbe: WARNING expected QCA9377 hw1.1 (revision 1)\n");
    }

    registerService();
    return true;
}

void Ath10kPciProbe::stop(IOService *provider) {
    unmapBar0();
    if (fPci) {
        fPci->close(this);
        fPci = nullptr;
    }
    super::stop(provider);
}

void Ath10kPciProbe::free() {
    unmapBar0();
    super::free();
}

bool Ath10kPciProbe::mapBar0() {
    if (!fPci) return false;
    fBar0Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!fBar0Map) return false;
    fBar0Length = fBar0Map->getLength();
    fBar0 = reinterpret_cast<volatile UInt8 *>(fBar0Map->getVirtualAddress());
    return fBar0 != nullptr;
}

void Ath10kPciProbe::unmapBar0() {
    if (fBar0Map) {
        fBar0Map->release();
        fBar0Map = nullptr;
    }
    fBar0 = nullptr;
    fBar0Length = 0;
}

UInt32 Ath10kPciProbe::read32(UInt32 offset) const {
    if (!fBar0 || offset + 4 > fBar0Length) return 0xffffffffu;
    const UInt32 value = OSReadLittleInt32(const_cast<UInt8 *>(fBar0 + offset), 0);
    OSSynchronizeIO();
    return value;
}