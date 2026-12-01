// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors
//
// HTC 服务表：记录 CONNECT_SERVICE_RESPONSE 分配的 endpoint / max message。
// 纯逻辑，宿主机可测；不负责发帧或 credit 记账。

#pragma once

#include "Ath10kHtcCodec.hpp"

namespace Ath10kCore {

static constexpr uint16_t kSvcRsvdCtrl   = 0x0001;
static constexpr uint16_t kSvcWMIControl = 0x0100;
static constexpr uint16_t kSvcHTTData    = 0x0300;

class HtcServices {
public:
    static constexpr uint8_t kMaxServices = 4;

    bool init(uint8_t maxEndpoints) {
        if (maxEndpoints == 0 || maxEndpoints > 32) return false;
        maxEndpoints_ = maxEndpoints;
        count_ = 0;
        return true;
    }

    bool add(const Htc::ServiceInfo &info) {
        if (!info.connected || !info.serviceId || !info.maxMessageSize)
            return false;
        if (info.endpoint == 0 || info.endpoint >= maxEndpoints_)
            return false;
        for (uint8_t i = 0; i < count_; ++i) {
            if (services_[i].serviceId == info.serviceId) return false;
        }
        if (count_ == kMaxServices) return false;
        services_[count_++] = info;
        return true;
    }

    const Htc::ServiceInfo *find(uint16_t serviceId) const {
        for (uint8_t i = 0; i < count_; ++i) {
            if (services_[i].serviceId == serviceId) return &services_[i];
        }
        return nullptr;
    }

    uint8_t endpoint(uint16_t serviceId) const {
        const auto *s = find(serviceId);
        return s ? s->endpoint : 0xff;
    }

    uint16_t maxMessage(uint16_t serviceId) const {
        const auto *s = find(serviceId);
        return s ? s->maxMessageSize : 0;
    }

    uint8_t count() const { return count_; }
    uint8_t maxEndpoints() const { return maxEndpoints_; }
    bool hasWmi() const { return find(kSvcWMIControl) != nullptr; }
    bool hasHtt() const { return find(kSvcHTTData) != nullptr; }

private:
    Htc::ServiceInfo services_[kMaxServices]{};
    uint8_t count_ = 0;
    uint8_t maxEndpoints_ = 0;
};

} // namespace Ath10kCore
