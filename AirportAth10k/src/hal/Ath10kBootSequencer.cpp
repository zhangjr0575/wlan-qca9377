// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kBootSequencer.hpp"

namespace Ath10kCore {

Status BootSequencer::step(BootStage stage, Action action, bool retryable) {
    stage_ = stage;
    const uint32_t maxAttempts = retryable ? 2u : 1u;
    Status status = Status::NotReady;
    for (uint32_t attempt = 0; attempt < maxAttempts; ++attempt) {
        ++attempts_;
        status = (hooks_.*action)();
        hooks_.onStage(stage, status);
        if (status == Status::Ok) return Status::Ok;
        lastError_ = status;
    }
    return fail(stage, status);
}

Status BootSequencer::fail(BootStage stage, Status status) {
    stage_ = BootStage::Failed;
    failedStage_ = stage;
    lastError_ = status;
    ready_ = false;
    hooks_.onStage(BootStage::Failed, status);
    return status;
}

Status BootSequencer::run() {
    reset();

    Status status = step(BootStage::Wake, &BootHooks::wake, true);
    if (status != Status::Ok) return status;

    status = step(BootStage::ColdReset, &BootHooks::coldReset, true);
    if (status != Status::Ok) return status;

    status = step(BootStage::TargetInit, &BootHooks::waitTargetInit, true);
    if (status != Status::Ok) return status;

    status = step(BootStage::WarmReset, &BootHooks::warmReset, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::CePipes, &BootHooks::initCePipes, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::CeInitConfig, &BootHooks::configureCeInitConfig, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::WakeCpu, &BootHooks::wakeTargetCpu, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::BmiTargetInfo, &BootHooks::bmiGetTargetInfo, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::BoardOtp, &BootHooks::uploadBoardAndOtp, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::Firmware, &BootHooks::downloadFirmware, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::HtcReady, &BootHooks::waitHtcReady, false);
    if (status != Status::Ok) return status;

    status = step(BootStage::WmiInit, &BootHooks::wmiInit, false);
    if (status != Status::Ok) return status;

    stage_ = BootStage::Ready;
    lastError_ = Status::Ok;
    ready_ = true;
    hooks_.onStage(BootStage::Ready, Status::Ok);
    return Status::Ok;
}

} // namespace Ath10kCore
