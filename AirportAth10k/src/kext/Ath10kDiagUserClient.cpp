// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
#include "Ath10kDiagUserClient.hpp"
#include "Ath10kPciDevice.hpp"

#include <IOKit/IOLib.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(Ath10kDiagUserClient, IOUserClient);

IOExternalMethodDispatch kAth10kDiagMethods[2] = {
    { &Ath10kDiagUserClient::sRunCommand, 1, 0, 1, 0 },
    { &Ath10kDiagUserClient::sConnect, 0, sizeof(Ath10kConnectRequest), 1, 0 },
};

bool Ath10kDiagUserClient::initWithTask(task_t owningTask, void *securityID,
                                        UInt32 type) {
    return super::initWithTask(owningTask, securityID, type);
}

IOReturn Ath10kDiagUserClient::clientClose() {
    fDevice = nullptr;
    return super::clientClose();
}

IOReturn Ath10kDiagUserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *dispatch,
                                              OSObject *target, void *reference) {
    if (selector > 1) return kIOReturnUnsupported;
    return super::externalMethod(selector, args, &kAth10kDiagMethods[selector],
                                 this, nullptr);
}

IOReturn Ath10kDiagUserClient::sRunCommand(OSObject *target, void *reference,
                                           IOExternalMethodArguments *args) {
    (void)reference;
    auto *self = OSDynamicCast(Ath10kDiagUserClient, target);
    if (!self || !self->fDevice || args->scalarInputCount < 1 ||
        args->scalarOutputCount < 1)
        return kIOReturnBadArgument;
    uint64_t result = 0;
    const IOReturn rc = self->fDevice->runLiveCommand(
        static_cast<uint32_t>(args->scalarInput[0]), result);
    args->scalarOutput[0] = result;
    return rc;
}

IOReturn Ath10kDiagUserClient::sConnect(OSObject *target, void *reference,
                                        IOExternalMethodArguments *args) {
    (void)reference;
    auto *self = OSDynamicCast(Ath10kDiagUserClient, target);
    if (!self || !self->fDevice || !args->structureInput ||
        args->structureInputSize < sizeof(Ath10kConnectRequest) ||
        args->scalarOutputCount < 1)
        return kIOReturnBadArgument;
    const auto *request = static_cast<const Ath10kConnectRequest *>(args->structureInput);
    uint64_t result = 0;
    const IOReturn rc = self->fDevice->runLiveConnect(*request, result);
    args->scalarOutput[0] = result;
    return rc;
}
