# SPDX-License-Identifier: GPL-3.0-or-later
#
# AirportAth10k 构建入口。
#
# 开发期通过 REF_ROOT 引用两个只读参考项目：
#   - Ath10kMac/MacKernelSDK  （内核 SDK）
#   - itlwm/include           （IO80211 私有头文件）
# 发布前应把 MacKernelSDK 作为 submodule、把 IO80211 头文件按目标 SDK 重新生成。

PROJ_ROOT := $(shell pwd)
REF_ROOT  ?= ..
MKSDK     ?= $(REF_ROOT)/Ath10kMac/MacKernelSDK
IO80211_INCLUDE ?= $(REF_ROOT)/itlwm/include
FW_DIR    ?= $(REF_ROOT)/Ath10kMac/firmware/QCA9377/hw1.0
FW_MANIFEST ?= $(REF_ROOT)/Ath10kMac/firmware/prepared/QCA9377-144d-4133/manifest.json

BUILD     := $(PROJ_ROOT)/build
OBJ       := $(BUILD)/obj
GEN       := $(BUILD)/generated

SDK       := $(shell xcrun --show-sdk-path)
CXX       := xcrun clang++
CC        := xcrun clang
LD        := xcrun clang++
ARCH      := -arch x86_64
MINOS     := -mmacosx-version-min=11.0

# 本 Makefile 的 kext/v2 是历史骨架；正式 Sequoia/WCL 生产产物由 refport/itlwm 的 Xcode scheme 构建。
IO80211_TARGET ?= __MAC_14_0

WARNINGS := -Wall -Wextra -Wno-unused-parameter -Wno-gnu-zero-variadic-macro-arguments

KFLAGS := $(ARCH) $(MINOS) -mkernel -DKERNEL \
          -I$(MKSDK)/Headers \
          -I$(SDK)/System/Library/Frameworks/Kernel.framework/Headers \
          -fno-stack-check -fno-stack-protector -fno-exceptions -fno-rtti

CXXFLAGS := $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) \
            -I$(PROJ_ROOT)/src/common -I$(PROJ_ROOT)/src/core \
            -I$(PROJ_ROOT)/src/m3 -I$(PROJ_ROOT)/src/m3/port/include -I$(PROJ_ROOT)/src/m3/port/shared -I$(PROJ_ROOT)/src/airport

# bootprobe 变体共用同一份 Ath10kPciDevice.cpp；扫描/WMI/诊断客户端代码
# 不是条件编译，因此每个变体都需要完整 include 路径和对应对象。
BOOT_INCLUDES := -I$(PROJ_ROOT)/src/common -I$(PROJ_ROOT)/src/core \
                 -I$(PROJ_ROOT)/src/hal -I$(PROJ_ROOT)/src/firmware \
                 -I$(PROJ_ROOT)/src/kext -I$(PROJ_ROOT)/src/m3 \
                 -I$(PROJ_ROOT)/src/m3/port/include -I$(PROJ_ROOT)/src/m3/port/shared

LDFLAGS := $(ARCH) -static -nostdlib -Xlinker -kext \
           $(MKSDK)/Library/x86_64/libkmod.a \
           $(MKSDK)/Library/universal/libkmodc++.a \
           -F$(SDK)/System/Library/Frameworks

KEXT      := $(BUILD)/AirportAth10k.kext
KEXT_BIN  := $(KEXT)/Contents/MacOS/AirportAth10k
PROBE     := $(BUILD)/Ath10kProbe.kext
PROBE_BIN := $(PROBE)/Contents/MacOS/Ath10kProbe
BOOT      := $(BUILD)/Ath10kBootProbe.kext
BOOT_BIN  := $(BOOT)/Contents/MacOS/Ath10kBootProbe
V2        := $(BUILD)/AirportAth10kV2.kext
V2_BIN    := $(V2)/Contents/MacOS/AirportAth10kV2

KEXT_SRC := \
    src/airport/AirportAth10k.cpp \
    src/airport/AirportAth10kInterface.cpp \
    src/airport/Apple80211Adapter.cpp \
    src/core/Ath10kScanCache.cpp \
    src/core/Ath10kWmiCodec.cpp

KEXT_OBJ := $(patsubst src/%.cpp,$(OBJ)/kext/%.o,$(KEXT_SRC)) $(OBJ)/kext/kmod_info_airport.o

V2_SRC := src/airport/v2/AirportAth10kV2.cpp src/airport/v2/AirportAth10kPciWrapper.cpp src/airport/v2/AirportAth10kEthernetInterface.cpp src/airport/v2/AirportAth10kSkywalkInterface.cpp
V2_OBJ := $(patsubst src/airport/v2/%.cpp,$(OBJ)/v2/%.o,$(V2_SRC)) $(OBJ)/v2/kmod_info_v2.o
V2_CXXFLAGS := $(CXXFLAGS) -DAIRPORT_WCL -DIO80211FAMILY_V2 \
               -D__IO80211_TARGET=__MAC_15_2 -I$(IO80211_INCLUDE) \
               -I$(PROJ_ROOT)/src/airport/v2 -I$(PROJ_ROOT)/src/airport/wcl

PROBE_SRC := src/probe/Ath10kPciProbe.cpp
PROBE_OBJ := $(OBJ)/probe/Ath10kPciProbe.o $(OBJ)/probe/kmod_info_probe.o
# Ath10kPciDevice.cpp 现在同时承载扫描/WMI/诊断客户端逻辑，所有 bootprobe
# 变体都必须链接同一组核心对象，否则 OpenCore 会因未解析符号跳过 kext。
BOOT_CORE_OBJ = $(OBJ)/$1/Ath10kScanCache.o $(OBJ)/$1/Ath10kWmiCodec.o \
                $(OBJ)/$1/Ath10kBssParser.o $(OBJ)/$1/Ath10kDiagUserClient.o
BOOT_OBJ  := $(OBJ)/boot/Ath10kPciDevice.o $(OBJ)/boot/kmod_info_bootprobe.o \
             $(call BOOT_CORE_OBJ,boot)
BOOT_BMI      := $(BUILD)/Ath10kBootProbeBmi.kext
BOOT_BMI_BIN  := $(BOOT_BMI)/Contents/MacOS/Ath10kBootProbe
BOOT_BMI_OBJ  := $(OBJ)/boot-bmi/Ath10kPciDevice.o $(OBJ)/boot-bmi/kmod_info_bootprobe.o \
                 $(call BOOT_CORE_OBJ,boot-bmi)
BOOT_UPLOAD      := $(BUILD)/Ath10kBootProbeUpload.kext
BOOT_UPLOAD_BIN  := $(BOOT_UPLOAD)/Contents/MacOS/Ath10kBootProbe
BOOT_UPLOAD_OBJ  := $(OBJ)/boot-upload/Ath10kPciDevice.o \
                    $(OBJ)/boot-upload/kmod_info_bootprobe.o \
                    $(OBJ)/boot-upload/Ath10kPayloadProfile.o \
                    $(OBJ)/boot-upload/Ath10kBmiBoot.o \
                    $(call BOOT_CORE_OBJ,boot-upload)
BOOT_OTP         := $(BUILD)/Ath10kBootProbeOtp.kext
BOOT_OTP_BIN     := $(BOOT_OTP)/Contents/MacOS/Ath10kBootProbe
BOOT_OTP_OBJ     := $(OBJ)/boot-otp/Ath10kPciDevice.o \
                    $(OBJ)/boot-otp/kmod_info_bootprobe.o \
                    $(OBJ)/boot-upload/Ath10kPayloadProfile.o \
                    $(OBJ)/boot-otp/Ath10kBmiBoot.o \
                    $(call BOOT_CORE_OBJ,boot-otp)
BOOT_FW          := $(BUILD)/Ath10kBootProbeFirmware.kext
BOOT_FW_BIN      := $(BOOT_FW)/Contents/MacOS/Ath10kBootProbe
BOOT_FW_OBJ      := $(OBJ)/boot-fw/Ath10kPciDevice.o \
                    $(OBJ)/boot-fw/kmod_info_bootprobe.o \
                    $(OBJ)/boot-upload/Ath10kPayloadProfile.o \
                    $(OBJ)/boot-fw/Ath10kBmiBoot.o \
                    $(OBJ)/boot-fw/Ath10kWmiCodec.o \
                    $(OBJ)/boot-fw/Ath10kDiagUserClient.o \
                    $(OBJ)/boot-fw/Ath10kBssParser.o \
                    $(OBJ)/boot-fw/Ath10kScanCache.o

TEST_SRC := \
    src/core/Ath10kScanCache.cpp \
    src/core/Ath10kWmiCodec.cpp \
    src/core/Ath10kBssParser.cpp \
    src/firmware/Ath10kFirmwarePlan.cpp \
    src/firmware/Ath10kBmiBoot.cpp \
    src/hal/Ath10kBootSequencer.cpp \
    tests/test_main.cpp \
    tests/test_scan_cache.cpp \
    tests/test_wmi_codec.cpp \
    tests/test_wcl_protocol.cpp \
    tests/test_hal.cpp \
    tests/test_boot_sequencer.cpp \
    tests/test_firmware.cpp \
    tests/test_ce_ring.cpp \
    tests/test_htc.cpp \
    tests/test_bss_parser.cpp \
    tests/test_firmware_plan.cpp \
    tests/test_bmi_boot.cpp \
    tests/test_htc_services.cpp \
    tests/test_m3_state.cpp \
    tests/test_rx_ownership.cpp

TEST_BIN := $(BUILD)/tests/ath10k-core-tests
SUPP_TEST_BIN := $(BUILD)/tests/supplicant-selftest

.PHONY: all kext probe bootprobe bootprobe-bmi bootprobe-upload bootprobe-otp bootprobe-firmware v2 production-sequoia check-production tests check firmware check-refs check-io80211 help clean

all: kext probe bootprobe tests

help:
	@echo "AirportAth10k targets:"
	@echo "  make kext       构建 native IO80211 适配骨架（legacy 接口，默认不挂接口）"
	@echo "  make probe      构建只读 PCI 诊断 kext（M0 真机验证）"
	@echo "  make bootprobe  构建唤醒/冷复位/chip ID 复核 kext（M1，会复位设备）"
	@echo "  make bootprobe-bmi  构建启用 CE0/CE1 + GET_TARGET_INFO 的诊断 kext（独立 bundle）"
	@echo "  make bootprobe-upload  额外上传 board 的诊断 kext（写入 target，仅 USB EFI）"
	@echo "  make bootprobe-otp     额外上传 board + OTP 的诊断 kext（写入 target，仅 USB EFI）"
	@echo "  make bootprobe-firmware  再上传 firmware 段的诊断 kext（写入 target，仅 USB EFI）"
	@echo "  make production-sequoia 构建并检查正式 Sequoia/WCL AirportItlwm.kext"
	@echo "  make check-production 仅构建并检查正式 Sequoia 生产产物"
	@echo "  make tests      构建并运行宿主机单元测试"
	@echo "  make firmware   校验固件/board 并生成 manifest + payload 头文件"
	@echo "  make check-refs 校验 Ath10kMac/itlwm 未被修改"
	@echo "  make clean      删除 build/（需要确认）"

kext: check-sdk check-io80211 $(KEXT_BIN)
	@plutil -lint $(KEXT)/Contents/Info.plist >/dev/null
	@echo "Built: $(KEXT)"

probe: check-sdk $(PROBE_BIN)
	@plutil -lint $(PROBE)/Contents/Info.plist >/dev/null
	@echo "Built: $(PROBE)"

bootprobe: check-sdk $(BOOT_BIN)
	@plutil -lint $(BOOT)/Contents/Info.plist >/dev/null
	@echo "Built: $(BOOT)"
	@echo "WARNING: Ath10kBootProbe resets the Wi-Fi device. Use USB EFI only."

bootprobe-bmi: check-sdk $(BOOT_BMI_BIN)
	@plutil -lint $(BOOT_BMI)/Contents/Info.plist >/dev/null
	@echo "Built: $(BOOT_BMI)"
	@echo "WARNING: Ath10kBootProbeBmi resets the device and performs CE0/CE1 DMA."

bootprobe-upload: check-sdk firmware $(BOOT_UPLOAD_BIN)
	@plutil -lint $(BOOT_UPLOAD)/Contents/Info.plist >/dev/null
	@echo "Built: $(BOOT_UPLOAD)"
	@echo "WARNING: Ath10kBootProbeUpload writes board data to the target. USB EFI only."

bootprobe-otp: check-sdk firmware $(BOOT_OTP_BIN)
	@plutil -lint $(BOOT_OTP)/Contents/Info.plist >/dev/null
	@echo "Built: $(BOOT_OTP)"
	@echo "WARNING: Ath10kBootProbeOtp writes board and executes OTP on the target. USB EFI only."

bootprobe-firmware: check-sdk firmware $(BOOT_FW_BIN)
	@plutil -lint $(BOOT_FW)/Contents/Info.plist >/dev/null
	@echo "Built: $(BOOT_FW)"
	@echo "WARNING: Ath10kBootProbeFirmware writes board/OTP/firmware to the target. USB EFI only."

production-sequoia:
	MAC_KERNEL_SDK_ROOT="$(abspath $(MKSDK))" BUILD_ROOT="$(BUILD)/sequoia" sh scripts/build-sequoia.sh

check-production: production-sequoia

tests: $(TEST_BIN) $(SUPP_TEST_BIN)
	@echo "Run: $(TEST_BIN)"
	@echo "Run: $(SUPP_TEST_BIN)"

check: tests kext probe bootprobe v2 check-production
	$(TEST_BIN)
	$(SUPP_TEST_BIN)
	sh scripts/check-kernel-crypto.sh
	sh scripts/check-hal-headers.sh
	sh scripts/check-bmi-build.sh
	sh scripts/check-io80211-abi.sh __MAC_14_0
	sh scripts/check-io80211-abi.sh __MAC_15_2

$(TEST_BIN): $(TEST_SRC) src/common/Ath10kTypes.hpp src/core/Ath10kScanCache.hpp src/core/Ath10kWmiCodec.hpp refport/itlwm/itlwm/hal_ath10k/Ath10kRxOwnership.hpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O2 -g $(WARNINGS) -I$(PROJ_ROOT)/src/common -I$(PROJ_ROOT)/src/core -I$(PROJ_ROOT)/src/hal -I$(PROJ_ROOT)/src/firmware -I$(PROJ_ROOT)/src/m3 -I$(PROJ_ROOT)/src/m3/port/include -I$(PROJ_ROOT)/src/m3/port/shared -I$(PROJ_ROOT)/src/airport/wcl -I$(PROJ_ROOT)/refport/itlwm/itlwm/hal_ath10k \
	    $(TEST_SRC) -o $@

$(SUPP_TEST_BIN): tests/test_supplicant.cpp tests/security_vectors.inc tests/rekey_vectors.inc src/core/Ath10kSupplicant.hpp src/core/Ath10kSecurity.hpp src/core/Ath10kPsk.hpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O2 -g $(WARNINGS) -I$(PROJ_ROOT)/src/common -I$(PROJ_ROOT)/src/core -I$(PROJ_ROOT)/tests \
	    tests/test_supplicant.cpp -o $@

check-sdk:
	@test -f "$(MKSDK)/Library/x86_64/libkmod.a" || \
	  (echo "ERROR: MacKernelSDK missing at $(MKSDK)"; exit 1)

check-io80211:
	@test -f "$(IO80211_INCLUDE)/Airport/IO80211Controller.h" || \
	  (echo "ERROR: IO80211 headers missing at $(IO80211_INCLUDE)"; exit 1)

$(KEXT_BIN): $(KEXT_OBJ) kext/AirportAth10k.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/AirportAth10k.kext/Contents/Info.plist $(KEXT)/Contents/Info.plist
	@chmod 644 $(KEXT)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(KEXT_OBJ)

$(PROBE_BIN): $(PROBE_OBJ) kext/Ath10kProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kProbe.kext/Contents/Info.plist $(PROBE)/Contents/Info.plist
	@chmod 644 $(PROBE)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(PROBE_OBJ)

$(BOOT_BIN): $(BOOT_OBJ) kext/Ath10kBootProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kBootProbe.kext/Contents/Info.plist $(BOOT)/Contents/Info.plist
	@chmod 644 $(BOOT)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(BOOT_OBJ)

$(BOOT_FW_BIN): $(BOOT_FW_OBJ) kext/Ath10kBootProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kBootProbe.kext/Contents/Info.plist $(BOOT_FW)/Contents/Info.plist
	@chmod 644 $(BOOT_FW)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(BOOT_FW_OBJ)

$(BOOT_OTP_BIN): $(BOOT_OTP_OBJ) kext/Ath10kBootProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kBootProbe.kext/Contents/Info.plist $(BOOT_OTP)/Contents/Info.plist
	@chmod 644 $(BOOT_OTP)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(BOOT_OTP_OBJ)

$(BOOT_UPLOAD_BIN): $(BOOT_UPLOAD_OBJ) kext/Ath10kBootProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kBootProbe.kext/Contents/Info.plist $(BOOT_UPLOAD)/Contents/Info.plist
	@chmod 644 $(BOOT_UPLOAD)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(BOOT_UPLOAD_OBJ)

$(BOOT_BMI_BIN): $(BOOT_BMI_OBJ) kext/Ath10kBootProbe.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/Ath10kBootProbe.kext/Contents/Info.plist $(BOOT_BMI)/Contents/Info.plist
	@chmod 644 $(BOOT_BMI)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(BOOT_BMI_OBJ)

v2: $(V2_BIN)

$(OBJ)/v2/%.o: src/airport/v2/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(V2_CXXFLAGS) -c $< -o $@

$(OBJ)/v2/kmod_info_v2.o: src/kext/kmod_info_v2.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(V2_BIN): $(V2_OBJ) kext/AirportAth10kV2.kext/Contents/Info.plist
	@mkdir -p $(dir $@)
	@cp kext/AirportAth10kV2.kext/Contents/Info.plist $(V2)/Contents/Info.plist
	@chmod 644 $(V2)/Contents/Info.plist
	$(LD) $(LDFLAGS) -o $@ $(V2_OBJ)

$(OBJ)/kext/airport/%.o: src/airport/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -D__IO80211_TARGET=$(IO80211_TARGET) -I$(IO80211_INCLUDE) -c $< -o $@

$(OBJ)/kext/core/%.o: src/core/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -D__IO80211_TARGET=$(IO80211_TARGET) -I$(IO80211_INCLUDE) -c $< -o $@

$(OBJ)/kext/kmod_info_airport.o: src/kext/kmod_info_airport.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/probe/%.o: src/probe/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) -I$(PROJ_ROOT)/src/common -I$(PROJ_ROOT)/src/hal -c $< -o $@

$(OBJ)/probe/kmod_info_probe.o: src/kext/kmod_info_probe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot/%.o: src/hal/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot/%.o: src/core/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot/%.o: src/kext/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot/kmod_info_bootprobe.o: src/kext/kmod_info_bootprobe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot-bmi/%.o: src/hal/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot-bmi/%.o: src/core/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot-bmi/%.o: src/kext/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -c $< -o $@

$(OBJ)/boot-bmi/kmod_info_bootprobe.o: src/kext/kmod_info_bootprobe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot-upload/%.o: src/hal/%.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-upload/%.o: src/core/%.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-upload/%.o: src/kext/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-upload/kmod_info_bootprobe.o: src/kext/kmod_info_bootprobe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot-otp/%.o: src/hal/%.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-otp/%.o: src/core/%.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-otp/%.o: src/kext/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-otp/kmod_info_bootprobe.o: src/kext/kmod_info_bootprobe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot-fw/%.o: src/hal/%.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/kmod_info_bootprobe.o: src/kext/kmod_info_bootprobe.c
	@mkdir -p $(dir $@)
	$(CC) $(KFLAGS) -c $< -o $@

$(OBJ)/boot-upload/Ath10kBmiBoot.o: src/firmware/Ath10kBmiBoot.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-otp/Ath10kBmiBoot.o: src/firmware/Ath10kBmiBoot.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/Ath10kBmiBoot.o: src/firmware/Ath10kBmiBoot.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/Ath10kDiagUserClient.o: src/kext/Ath10kDiagUserClient.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/Ath10kBssParser.o: src/core/Ath10kBssParser.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/Ath10kScanCache.o: src/core/Ath10kScanCache.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-fw/Ath10kWmiCodec.o: src/core/Ath10kWmiCodec.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -DATH10K_BOOTPROBE_BMI=1 -DATH10K_BOOTPROBE_UPLOAD=1 -DATH10K_BOOTPROBE_OTP=1 -DATH10K_BOOTPROBE_FIRMWARE=1 \
	    -fapple-kext -std=c++17 $(WARNINGS) \
	    $(BOOT_INCLUDES) -I$(GEN) -c $< -o $@

$(OBJ)/boot-upload/Ath10kPayloadProfile.o: src/probe/Ath10kPayloadProfile.cpp $(GEN)/Ath10kPayload.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(KFLAGS) -fapple-kext -std=c++17 $(WARNINGS) \
	    -I$(GEN) $(BOOT_INCLUDES) -c $< -o $@

firmware:
	@mkdir -p $(GEN)
	python3 scripts/prepare-firmware.py --firmware-dir "$(FW_DIR)" \
	    --reference-manifest "$(FW_MANIFEST)" --output "$(GEN)"

check-refs:
	@sh scripts/check-references.sh

clean:
	@echo "Refusing to delete without confirmation. Remove $(BUILD) manually after review."
	@echo "Suggested: rm -rf $(BUILD)"