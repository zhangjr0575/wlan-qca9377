// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kBootSequencer.hpp"

#include <string>
#include <vector>

using namespace Ath10kCore;

namespace {

struct MockHooks : BootHooks {
    std::vector<std::string> calls;
    int wakeFails = 0;
    int coldResetFails = 0;
    int targetInitFails = 0;
    int firmwareFails = 0;

    Status wake() override {
        calls.push_back("wake");
        return wakeFails-- > 0 ? Status::Timeout : Status::Ok;
    }
    Status coldReset() override {
        calls.push_back("cold-reset");
        return coldResetFails-- > 0 ? Status::Timeout : Status::Ok;
    }
    Status waitTargetInit() override {
        calls.push_back("target-init");
        return targetInitFails-- > 0 ? Status::Timeout : Status::Ok;
    }
    Status warmReset() override {
        calls.push_back("warm-reset");
        return Status::Ok;
    }
    Status initCePipes() override {
        calls.push_back("ce-pipes");
        return Status::Ok;
    }
    Status configureCeInitConfig() override {
        calls.push_back("ce-init-config");
        return Status::Ok;
    }
    Status wakeTargetCpu() override {
        calls.push_back("wake-cpu");
        return Status::Ok;
    }
    Status bmiGetTargetInfo() override {
        calls.push_back("bmi-target-info");
        return Status::Ok;
    }
    Status uploadBoardAndOtp() override {
        calls.push_back("board-otp");
        return Status::Ok;
    }
    Status downloadFirmware() override {
        calls.push_back("firmware");
        return firmwareFails-- > 0 ? Status::FirmwareError : Status::Ok;
    }
    Status waitHtcReady() override {
        calls.push_back("htc-ready");
        return Status::Ok;
    }
    Status wmiInit() override {
        calls.push_back("wmi-init");
        return Status::Ok;
    }
};

} // namespace

void testBootSequencer() {
    {
        MockHooks hooks;
        BootSequencer boot(hooks);
        CHECK(boot.run() == Status::Ok);
        CHECK(boot.ready());
        CHECK(boot.stage() == BootStage::Ready);
        CHECK_EQ(boot.attempts(), 12u);
        const char *expected[] = {
            "wake", "cold-reset", "target-init", "warm-reset", "ce-pipes",
            "ce-init-config", "wake-cpu", "bmi-target-info", "board-otp",
            "firmware", "htc-ready", "wmi-init"
        };
        CHECK_EQ(hooks.calls.size(), 12u);
        for (unsigned i = 0; i < 12 && i < hooks.calls.size(); ++i)
            CHECK(hooks.calls[i] == expected[i]);
    }
    {
        MockHooks hooks;
        hooks.firmwareFails = 1;
        BootSequencer boot(hooks);
        CHECK(boot.run() == Status::FirmwareError);
        CHECK(!boot.ready());
        CHECK(boot.stage() == BootStage::Failed);
        CHECK(boot.failedStage() == BootStage::Firmware);
        CHECK(boot.lastError() == Status::FirmwareError);
        for (const auto &call : hooks.calls) CHECK(call != "htc-ready");
        for (const auto &call : hooks.calls) CHECK(call != "wmi-init");
    }
    {
        MockHooks hooks;
        hooks.wakeFails = 1;
        BootSequencer boot(hooks);
        CHECK(boot.run() == Status::Ok);
        CHECK_EQ(boot.attempts(), 13u);
    }
    {
        MockHooks hooks;
        hooks.coldResetFails = 2;
        BootSequencer boot(hooks);
        CHECK(boot.run() == Status::Timeout);
        CHECK(boot.failedStage() == BootStage::ColdReset);
        CHECK_EQ(boot.attempts(), 3u); // wake 1 + cold-reset 2
    }
    {
        MockHooks hooks;
        BootSequencer boot(hooks);
        CHECK(boot.run() == Status::Ok);
        boot.reset();
        CHECK(!boot.ready());
        CHECK(boot.stage() == BootStage::PciReady);
        CHECK(boot.run() == Status::Ok);
    }
}
