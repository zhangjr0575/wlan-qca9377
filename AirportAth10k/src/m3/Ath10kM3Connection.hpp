// SPDX-License-Identifier: GPL-3.0-or-later
// M3 STA 连接状态机：只负责顺序/前置条件，不直接访问硬件。
#pragma once
#include "Ath10kTypes.hpp"

namespace Ath10kCore {

enum class M3Stage : uint32_t {
    Idle = 0,
    VdevCreate,
    VdevStart,
    PeerCreate,
    PeerMap,
    Auth,
    Assoc,
    PeerAssoc,
    Authorized,
    Failed,
};

inline const char *m3StageName(M3Stage stage) {
    switch (stage) {
    case M3Stage::Idle: return "idle";
    case M3Stage::VdevCreate: return "vdev-create";
    case M3Stage::VdevStart: return "vdev-start";
    case M3Stage::PeerCreate: return "peer-create";
    case M3Stage::PeerMap: return "peer-map";
    case M3Stage::Auth: return "auth";
    case M3Stage::Assoc: return "assoc";
    case M3Stage::PeerAssoc: return "peer-assoc";
    case M3Stage::Authorized: return "authorized";
    case M3Stage::Failed: return "failed";
    }
    return "unknown";
}

class M3Connection {
public:
    bool begin(const BssEntry &bss) {
        if (bss.bssid.isZero() || bss.ssidLength == 0 || bss.channel == 0) {
            fail("invalid-bss");
            return false;
        }
        target_ = bss;
        peerId_ = 0xffffu;
        stage_ = M3Stage::VdevCreate;
        error_ = nullptr;
        return true;
    }

    bool onVdevCreated() {
        return require(M3Stage::VdevCreate) && advance(M3Stage::VdevStart);
    }

    bool onVdevStarted(uint32_t status) {
        if (!require(M3Stage::VdevStart)) return false;
        if (status != 0) { fail("vdev-start-rejected"); return false; }
        return advance(M3Stage::PeerCreate);
    }

    bool onPeerCreated() {
        return require(M3Stage::PeerCreate) && advance(M3Stage::PeerMap);
    }

    bool onPeerMapped(uint16_t peerId, uint8_t vdevId, const MacAddress &bssid) {
        if (!require(M3Stage::PeerMap)) return false;
        if (vdevId != 0 || !bssid.equals(target_.bssid) || peerId == 0xffffu) {
            fail("peer-map-mismatch");
            return false;
        }
        peerId_ = peerId;
        return advance(M3Stage::Auth);
    }

    bool onAuthSent() { return require(M3Stage::Auth); }
    bool onAuthResponse(uint32_t status) {
        if (!require(M3Stage::Auth)) return false;
        if (status != 0) { fail("auth-rejected"); return false; }
        return advance(M3Stage::Assoc);
    }

    void fail(const char *reason) {
        stage_ = M3Stage::Failed;
        error_ = reason ? reason : "m3-failure";
    }

    M3Stage stage() const { return stage_; }
    const char *stageName() const { return m3StageName(stage_); }
    const char *error() const { return error_; }
    const BssEntry &target() const { return target_; }
    uint16_t peerId() const { return peerId_; }
    bool authAllowed() const { return stage_ == M3Stage::Auth; }

private:
    bool require(M3Stage expected) {
        if (stage_ == expected) return true;
        fail("m3-out-of-order");
        return false;
    }
    bool advance(M3Stage next) {
        stage_ = next;
        return true;
    }

    M3Stage stage_ = M3Stage::Idle;
    BssEntry target_{};
    uint16_t peerId_ = 0xffffu;
    const char *error_ = nullptr;
};

} // namespace Ath10kCore
