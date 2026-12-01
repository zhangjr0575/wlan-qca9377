// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// CE ring 的纯索引模型。真正的 DMA 地址/同步由 IOKit 层负责；
// 这里只验证所有权、满/空、完成推进等逻辑，可在宿主机测试。

#pragma once

#include "Ath10kRegisters.hpp"

namespace Ath10kCore {

class SourceRing {
public:
    bool init(Reg::CeDescriptor *descriptors, uint32_t entries) {
        if (!descriptors || entries < 2 || (entries & (entries - 1)) != 0) return false;
        descriptors_ = descriptors;
        entries_ = entries;
        writeIndex_ = 0;
        deviceReadIndex_ = 0;
        count_ = 0;
        return true;
    }

    bool enqueue(uint32_t address, uint16_t nbytes, uint16_t flags) {
        if (!descriptors_ || count_ == entries_) return false;
        Reg::CeDescriptor &d = descriptors_[writeIndex_];
        d.address = address;
        d.nbytes = nbytes;
        d.flags = flags;
        writeIndex_ = Reg::ceRingNext(writeIndex_, entries_);
        ++count_;
        return true;
    }

    // 设备更新 current_src_read；只接受合法索引。
    bool setDeviceReadIndex(uint32_t index) {
        if (!descriptors_ || index >= entries_) return false;
        deviceReadIndex_ = index;
        count_ = (writeIndex_ - index) & (entries_ - 1);
        return true;
    }

    bool full() const { return descriptors_ && count_ == entries_; }
    bool empty() const { return count_ == 0; }
    uint32_t count() const { return count_; }
    uint32_t writeIndex() const { return writeIndex_; }
    uint32_t deviceReadIndex() const { return deviceReadIndex_; }
    uint32_t entries() const { return entries_; }
    const Reg::CeDescriptor *descriptors() const { return descriptors_; }

private:
    Reg::CeDescriptor *descriptors_ = nullptr;
    uint32_t entries_ = 0;
    uint32_t writeIndex_ = 0;
    uint32_t deviceReadIndex_ = 0;
    uint32_t count_ = 0;
};

class DestinationRing {
public:
    bool init(Reg::CeDescriptor *descriptors, uint32_t entries) {
        if (!descriptors || entries < 2 || (entries & (entries - 1)) != 0) return false;
        descriptors_ = descriptors;
        entries_ = entries;
        hostReadIndex_ = 0;
        deviceWriteIndex_ = 0;
        count_ = 0;
        return true;
    }

    bool setDeviceWriteIndex(uint32_t index) {
        if (!descriptors_ || index >= entries_) return false;
        deviceWriteIndex_ = index;
        count_ = (index - hostReadIndex_) & (entries_ - 1);
        return true;
    }

    const Reg::CeDescriptor *peek() const {
        if (!descriptors_ || count_ == 0) return nullptr;
        return &descriptors_[hostReadIndex_];
    }

    bool consume() {
        if (!descriptors_ || count_ == 0) return false;
        hostReadIndex_ = Reg::ceRingNext(hostReadIndex_, entries_);
        --count_;
        return true;
    }

    bool empty() const { return count_ == 0; }
    uint32_t count() const { return count_; }
    uint32_t hostReadIndex() const { return hostReadIndex_; }
    uint32_t deviceWriteIndex() const { return deviceWriteIndex_; }
    uint32_t entries() const { return entries_; }

private:
    Reg::CeDescriptor *descriptors_ = nullptr;
    uint32_t entries_ = 0;
    uint32_t hostReadIndex_ = 0;
    uint32_t deviceWriteIndex_ = 0;
    uint32_t count_ = 0;
};

} // namespace Ath10kCore
