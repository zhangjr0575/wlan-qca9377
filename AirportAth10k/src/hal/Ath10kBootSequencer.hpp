// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// 固件启动的阶段状态机。只负责顺序/重试/错误记录；
// 具体寄存器/DMA/BMI 操作由 BootHooks 实现（真机或 mock）。
// 这样启动顺序可以在宿主机上完整测试。

#pragma once

#include "Ath10kTypes.hpp"

namespace Ath10kCore {

enum class BootStage : uint32_t {
    PciReady = 0,
    Wake,
    ColdReset,
    TargetInit,
    WarmReset,
    CePipes,
    CeInitConfig,
    WakeCpu,
    BmiTargetInfo,
    BoardOtp,
    Firmware,
    HtcReady,
    WmiInit,
    Ready,
    Failed,
    Quarantined,
};

inline const char *bootStageName(BootStage stage) {
    switch (stage) {
        case BootStage::PciReady:      return "pci-ready";
        case BootStage::Wake:          return "wake";
        case BootStage::ColdReset:     return "cold-reset";
        case BootStage::TargetInit:    return "target-init";
        case BootStage::WarmReset:     return "warm-reset";
        case BootStage::CePipes:       return "ce-pipes";
        case BootStage::CeInitConfig:  return "ce-init-config";
        case BootStage::WakeCpu:       return "wake-cpu";
        case BootStage::BmiTargetInfo: return "bmi-target-info";
        case BootStage::BoardOtp:      return "board-otp";
        case BootStage::Firmware:      return "firmware";
        case BootStage::HtcReady:      return "htc-ready";
        case BootStage::WmiInit:       return "wmi-init";
        case BootStage::Ready:         return "ready";
        case BootStage::Failed:        return "failed";
        case BootStage::Quarantined:   return "quarantined";
    }
    return "unknown";
}

class BootHooks {
public:
    virtual ~BootHooks() = default;

    virtual Status wake() = 0;
    virtual Status coldReset() = 0;
    virtual Status waitTargetInit() = 0;
    virtual Status warmReset() = 0;
    virtual Status initCePipes() = 0;
    virtual Status configureCeInitConfig() = 0;
    virtual Status wakeTargetCpu() = 0;
    virtual Status bmiGetTargetInfo() = 0;
    virtual Status uploadBoardAndOtp() = 0;
    virtual Status downloadFirmware() = 0;
    virtual Status waitHtcReady() = 0;
    virtual Status wmiInit() = 0;

    // 可选：实现者可以记录阶段/错误；默认不做事。
    virtual void onStage(BootStage stage, Status status) {
        (void)stage;
        (void)status;
    }
};

class BootSequencer {
public:
    explicit BootSequencer(BootHooks &hooks) : hooks_(hooks) {}

    // 从头执行。失败时停在 Failed，可通过 reset() 后重试。
    Status run();

    void reset() {
        stage_ = BootStage::PciReady;
        lastError_ = Status::Ok;
        failedStage_ = BootStage::PciReady;
        attempts_ = 0;
        ready_ = false;
    }

    BootStage stage() const { return stage_; }
    BootStage failedStage() const { return failedStage_; }
    Status lastError() const { return lastError_; }
    uint32_t attempts() const { return attempts_; }
    bool ready() const { return ready_; }

    // 硬件/DMA 所有权不确定时，禁止继续，也禁止自动重试。
    void quarantine(const char *reason) {
        stage_ = BootStage::Quarantined;
        lastError_ = Status::DmaQuarantined;
        (void)reason;
        ready_ = false;
    }

private:
    using Action = Status (BootHooks::*)();

    Status step(BootStage stage, Action action, bool retryable);
    Status fail(BootStage stage, Status status);

    BootHooks &hooks_;
    BootStage stage_ = BootStage::PciReady;
    BootStage failedStage_ = BootStage::PciReady;
    Status lastError_ = Status::Ok;
    uint32_t attempts_ = 0;
    bool ready_ = false;
};

} // namespace Ath10kCore