// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 只读 PCI 诊断 kext（M0）。不启用 bus master、不做 DMA、不复位、不下载固件。

#pragma once

#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>

class Ath10kPciProbe : public IOService {
    OSDeclareDefaultStructors(Ath10kPciProbe)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    bool mapBar0();
    void unmapBar0();
    UInt32 read32(UInt32 offset) const;

    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fBar0Map = nullptr;
    volatile UInt8 *fBar0 = nullptr;
    IOPhysicalLength fBar0Length = 0;
};