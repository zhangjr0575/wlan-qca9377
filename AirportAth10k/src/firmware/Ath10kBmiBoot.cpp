// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "Ath10kBmiBoot.hpp"
#include "Ath10kFirmwarePlan.hpp"

namespace Ath10kCore {

bool BmiBoot::exchange(const uint8_t *request, uint32_t requestLength,
                       uint8_t *response, uint32_t &responseLength) {
    return transport_.exchange(request, requestLength, response, responseLength);
}

bool BmiBoot::getTargetInfo(Bmi::TargetInfo &out) {
    uint8_t request[Bmi::kMaxCommandBytes];
    uint8_t response[Bmi::kMaxCommandBytes];
    const uint32_t requestLength = Bmi::buildGetTargetInfo(request, sizeof(request));
    if (!requestLength) return false;
    uint32_t responseLength = sizeof(response);
    if (!exchange(request, requestLength, response, responseLength)) return false;
    const auto parsed = Bmi::parseGetTargetInfo(response, responseLength);
    if (!parsed.valid) return false;
    out = parsed.info;
    return true;
}

bool BmiBoot::readMemory(uint32_t address, uint8_t *out, uint32_t length) {
    if (!out || !length) return false;
    uint8_t request[Bmi::kMaxCommandBytes];
    uint8_t response[Bmi::kMaxCommandBytes];
    uint32_t done = 0;
    while (done < length) {
        const uint32_t chunk = (length - done) < sizeof(response)
                                   ? (length - done)
                                   : sizeof(response);
        if ((chunk & 3u) || (address & 3u)) return false;
        const uint32_t requestLength =
            Bmi::buildReadMemory(request, sizeof(request), address, chunk);
        if (!requestLength) return false;
        uint32_t responseLength = sizeof(response);
        if (!exchange(request, requestLength, response, responseLength)) return false;
        if (responseLength < chunk) return false;
        copyBytes(out + done, response, chunk);
        done += chunk;
        address += chunk;
    }
    return true;
}

bool BmiBoot::writeMemory(uint32_t address, const uint8_t *data, uint32_t length) {
    lastError_ = "write-invalid";
    if (!data || !length || (address & 3u)) return false;

    uint8_t request[Bmi::kMaxCommandBytes];
    uint32_t done = 0;
    while (done < length) {
        const uint32_t left = length - done;
        const uint32_t chunk = left < Bmi::kWritePayloadBytes
                                   ? left
                                   : Bmi::kWritePayloadBytes;
        uint32_t consumed = 0;
        const uint32_t requestLength = Bmi::buildWriteMemory(
            request, sizeof(request), address + done, data + done, chunk, consumed);
        if (!requestLength || consumed != chunk ||
            !transport_.send(request, requestLength)) {
            lastError_ = "write-send";
            return false;
        }
        done += consumed;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::execute(uint32_t address, uint32_t parameter, uint32_t &result) {
    uint8_t request[Bmi::kMaxCommandBytes];
    uint8_t response[Bmi::kMaxCommandBytes];
    const uint32_t requestLength =
        Bmi::buildExecute(request, sizeof(request), address, parameter);
    if (!requestLength) return false;
    uint32_t responseLength = sizeof(response);
    if (!exchange(request, requestLength, response, responseLength)) return false;
    if (responseLength < 4) return false;
    result = readLe32(response);
    return true;
}

bool BmiBoot::configureBootHostInterest(uint16_t deviceId) {
    lastError_ = "hi-config-invalid";
    uint8_t word[4];
    uint8_t optionBytes[4];
    if (!readMemory(kBootHIOptionAddress, optionBytes, sizeof(optionBytes))) {
        lastError_ = "hi-option-read";
        return false;
    }
    uint32_t option = readLe32(optionBytes);
    if (option == 0xffffffffu) {
        lastError_ = "hi-option-invalid";
        return false;
    }
    option |= kBootHIOptionBits;

    writeLe32(word, kBootHTCProtocolVersion);
    if (!writeMemory(kBootHIAppAddress, word, 4)) {
        lastError_ = "hi-app";
        return false;
    }
    writeLe32(word, option);
    if (!writeMemory(kBootHIOptionAddress, word, 4)) {
        lastError_ = "hi-option-write";
        return false;
    }
    writeLe32(word, 0);
    if (!writeMemory(kBootHIHostBEAddress, word, 4) ||
        !writeMemory(kBootHIFWSwapAddress, word, 4)) {
        lastError_ = "hi-endian";
        return false;
    }
    writeLe32(word, deviceId);
    if (!writeMemory(kBootHIPCIIdAddress, word, 4)) {
        lastError_ = "hi-pci-id";
        return false;
    }

    uint8_t verify[4];
    if (!readMemory(kBootHIAppAddress, verify, 4) ||
        readLe32(verify) != kBootHTCProtocolVersion) {
        lastError_ = "hi-app-readback";
        return false;
    }
    if (!readMemory(kBootHIOptionAddress, verify, 4) ||
        readLe32(verify) != option) {
        lastError_ = "hi-option-readback";
        return false;
    }
    if (!readMemory(kBootHIPCIIdAddress, verify, 4) ||
        readLe32(verify) != deviceId) {
        lastError_ = "hi-pci-id-readback";
        return false;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::finishBootHostInterest(uint16_t deviceId, uint32_t boardAddress) {
    lastError_ = "hi-final-invalid";
    uint8_t word[4];
    writeLe32(word, 0);
    if (!writeMemory(kBootHISerialAddress, word, 4)) {
        lastError_ = "hi-serial";
        return false;
    }

    struct Check { uint32_t address; uint32_t expected; const char *error; };
    const Check checks[] = {
        {kBootHIAppAddress, kBootHTCProtocolVersion, "hi-app-final"},
        {kBootHIHostBEAddress, 0, "hi-host-be-final"},
        {kBootHIFWSwapAddress, 0, "hi-fw-swap-final"},
        {kBootHIPCIIdAddress, deviceId, "hi-pci-id-final"},
    };
    uint8_t observed[4];
    for (const Check &check : checks) {
        if (!readMemory(check.address, observed, sizeof(observed)) ||
            readLe32(observed) != check.expected) {
            lastError_ = check.error;
            return false;
        }
    }
    if (!readMemory(kBootHIOptionAddress, observed, sizeof(observed))) {
        lastError_ = "hi-option-final";
        return false;
    }
    const uint32_t option = readLe32(observed);
    if (option != (kBootHIOptionBits) &&
        option != (kBootHIOptionBits | kBootHIOptionBMICreditLimit)) {
        // 允许 target 在 OTP/WLAN 加载后追加 BMI credit limit 位。
        if ((option & ~kBootHIOptionBMICreditLimit) != kBootHIOptionBits) {
            lastError_ = "hi-option-final-mismatch";
            return false;
        }
    }

    uint8_t board[8];
    if (!readMemory(kHostInterestBoardDataAddress, board, sizeof(board)) ||
        readLe32(board) != boardAddress || readLe32(board + 4) != 1) {
        lastError_ = "hi-board-final";
        return false;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::uploadBoard(uint32_t address) {
    lastError_ = "board-invalid";
    if (!profileAvailable(profile_) || !boardAddressValid(profile_, address))
        return false;
    if (!writeMemory(address, profile_.board, profile_.boardSize))
        return false;

    const uint32_t initialized = 1;
    uint8_t flag[4];
    writeLe32(flag, initialized);
    if (!writeMemory(kHostInterestBoardDataAddress + 4, flag, sizeof(flag))) {
        lastError_ = "board-init-flag";
        return false;
    }

    // 全量读回 board，尽早发现 CE/BMI 写丢包。
    uint8_t verify[256];
    for (uint32_t offset = 0; offset < profile_.boardSize;) {
        const uint32_t left = profile_.boardSize - offset;
        const uint32_t chunk = left < sizeof(verify) ? left : sizeof(verify);
        if (!readMemory(address + offset, verify, chunk)) {
            lastError_ = "board-readback";
            return false;
        }
        if (compareBytes(verify, profile_.board + offset, chunk) != 0) {
            lastError_ = "board-readback-mismatch";
            return false;
        }
        offset += chunk;
    }
    uint8_t initReadback[4];
    if (!readMemory(kHostInterestBoardDataAddress + 4, initReadback, sizeof(initReadback)) ||
        readLe32(initReadback) != initialized) {
        lastError_ = "board-init-readback";
        return false;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::uploadOtp() {
    lastError_ = "otp-invalid";
    if (!profileAvailable(profile_) || !profile_.otp || !profile_.otpSize)
        return false;

    uint8_t request[Bmi::kMaxCommandBytes];
    uint32_t length = Bmi::buildLzStreamStart(request, sizeof(request), Bmi::kOtpLoadAddress);
    if (!length || !transport_.send(request, length)) {
        lastError_ = "otp-lz-start";
        return false;
    }

    const uint32_t padded = (profile_.otpSize + 3u) & ~3u;
    uint8_t chunk[Bmi::kLzPayloadBytes];
    uint32_t offset = 0;
    while (offset < padded) {
        const uint32_t left = padded - offset;
        const uint32_t size = left < sizeof(chunk) ? left : sizeof(chunk);
        zeroBytes(chunk, size);
        const uint32_t available = offset < profile_.otpSize
                                       ? profile_.otpSize - offset
                                       : 0;
        const uint32_t copy = available < size ? available : size;
        if (copy) copyBytes(chunk, profile_.otp + offset, copy);
        uint32_t consumed = 0;
        length = Bmi::buildLzData(request, sizeof(request), chunk, size, consumed);
        if (!length || consumed != size || !transport_.send(request, length)) {
            lastError_ = "otp-lz-data";
            return false;
        }
        offset += size;
    }

    length = Bmi::buildLzStreamStart(request, sizeof(request), 0);
    if (!length || !transport_.send(request, length)) {
        lastError_ = "otp-lz-flush";
        return false;
    }

    uint32_t result = 0xffffffffu;
    if (!execute(Bmi::kOtpLoadAddress, Bmi::kOtpExecuteParam, result)) {
        lastError_ = "otp-execute";
        return false;
    }
    if (!Bmi::otpResultAccepted(result, profile_.otpIgnoreResult)) {
        lastError_ = "otp-result-rejected";
        return false;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::uploadFirmware() {
    lastError_ = "firmware-invalid";
    if (!profileAvailable(profile_) || !profile_.firmware || !profile_.firmwareSize)
        return false;

    // Ath10kMac runBMIFirmwareDownloadTest: firmware is downloaded as a BMI
    // LZ stream to the target load address, then flushed with address 0.
    uint8_t request[Bmi::kMaxCommandBytes];
    uint32_t length = Bmi::buildLzStreamStart(request, sizeof(request),
                                             Bmi::kFirmwareLoadAddress);
    if (!length || !transport_.send(request, length)) {
        lastError_ = "firmware-lz-start";
        return false;
    }

    const uint32_t padded = (profile_.firmwareSize + 3u) & ~3u;
    uint8_t chunk[Bmi::kLzPayloadBytes];
    uint32_t offset = 0;
    while (offset < padded) {
        const uint32_t left = padded - offset;
        const uint32_t size = left < sizeof(chunk) ? left : sizeof(chunk);
        zeroBytes(chunk, size);
        const uint32_t available = offset < profile_.firmwareSize
                                       ? profile_.firmwareSize - offset
                                       : 0;
        const uint32_t copy = available < size ? available : size;
        if (copy) copyBytes(chunk, profile_.firmware + offset, copy);
        uint32_t consumed = 0;
        length = Bmi::buildLzData(request, sizeof(request), chunk, size, consumed);
        if (!length || consumed != size || !transport_.send(request, length)) {
            lastError_ = "firmware-lz-data";
            return false;
        }
        offset += size;
    }

    length = Bmi::buildLzStreamStart(request, sizeof(request), 0);
    if (!length || !transport_.send(request, length)) {
        lastError_ = "firmware-lz-flush";
        return false;
    }

    // Ath10kMac: post-download BMI_GET_TARGET_INFO proves the target is alive.
    uint8_t response[Bmi::kMaxCommandBytes];
    uint32_t responseLength = sizeof(response);
    const uint32_t command = Bmi::kGetTargetInfo;
    uint8_t infoRequest[4];
    writeLe32(infoRequest, command);
    if (!exchange(infoRequest, sizeof(infoRequest), response, responseLength)) {
        lastError_ = "firmware-post-probe";
        return false;
    }
    const auto parsed = Bmi::parseGetTargetInfo(response, responseLength);
    if (!parsed.valid || parsed.info.length != responseLength) {
        lastError_ = "firmware-post-probe-invalid";
        return false;
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::verifyFirmwareSamples(uint32_t sampleBytes) {
    lastError_ = "firmware-verify-invalid";
    if (!profileAvailable(profile_) || !profile_.firmware || !sampleBytes)
        return false;
    uint8_t buffer[64];
    if (sampleBytes > sizeof(buffer)) sampleBytes = sizeof(buffer);
    for (uint32_t i = 0; i < profile_.segmentCount; ++i) {
        const FirmwareSegment &s = profile_.segments[i];
        const uint32_t sample = s.length < sampleBytes ? s.length : sampleBytes;
        if (!sample) return false;
        if (!readMemory(s.address, buffer, sample) ||
            compareBytes(buffer, profile_.firmware + s.offset, sample) != 0) {
            lastError_ = "firmware-verify-head";
            return false;
        }
        if (s.length > sample) {
            uint32_t tailOffset = (s.length - sample) & ~3u;
            if (tailOffset + sample > s.length) tailOffset = s.length - sample;
            if ((tailOffset & 3u) || tailOffset + sample > s.length) {
                lastError_ = "firmware-verify-align";
                return false;
            }
            if (!readMemory(s.address + tailOffset, buffer, sample) ||
                compareBytes(buffer, profile_.firmware + s.offset + tailOffset,
                             sample) != 0) {
                lastError_ = "firmware-verify-tail";
                return false;
            }
        }
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::verifyFirmwareFull(uint32_t &readbackBytes) {
    lastError_ = "firmware-full-invalid";
    readbackBytes = 0;
    if (!profileAvailable(profile_) || !profile_.firmware || !profile_.firmwareSize)
        return false;
    uint8_t chunk[Bmi::kMaxCommandBytes];
    for (uint32_t i = 0; i < profile_.segmentCount; ++i) {
        const FirmwareSegment &s = profile_.segments[i];
        for (uint32_t offset = 0; offset < s.length; ) {
            const uint32_t left = s.length - offset;
            // BMI READ requires 4-byte aligned address and length. Read a
            // rounded-up chunk, compare only the bytes owned by this segment.
            uint32_t size = left > 252 ? 252u : ((left + 3u) & ~3u);
            if (size == 0) break;
            const uint32_t compare = left < size ? left : size;
            if (!readMemory(s.address + offset, chunk, size) ||
                compareBytes(chunk, profile_.firmware + s.offset + offset, compare) != 0) {
                lastError_ = "firmware-full-readback";
                return false;
            }
            offset += compare;
            readbackBytes += compare;
        }
    }
    lastError_ = "ok";
    return true;
}

bool BmiBoot::readBoardData(uint32_t &boardAddress, bool &initialized) {
    uint8_t data[8];
    if (!readMemory(kHostInterestBoardDataAddress, data, sizeof(data))) return false;
    boardAddress = readLe32(data);
    initialized = readLe32(data + 4) != 0;
    return true;
}

} // namespace Ath10kCore
