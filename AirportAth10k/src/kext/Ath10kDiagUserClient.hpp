// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
#pragma once

#include <IOKit/IOUserClient.h>
#include "Ath10kConnectRequest.hpp"

class Ath10kPciDevice;

class Ath10kDiagUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Ath10kDiagUserClient)

public:
    void setDevice(Ath10kPciDevice *device) { fDevice = device; }
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    static IOReturn sRunCommand(OSObject *target, void *reference,
                                IOExternalMethodArguments *args);
    static IOReturn sConnect(OSObject *target, void *reference,
                             IOExternalMethodArguments *args);

private:
    Ath10kPciDevice *fDevice = nullptr;
};
