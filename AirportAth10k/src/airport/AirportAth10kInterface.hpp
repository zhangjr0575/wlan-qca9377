// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#pragma once

#include <IOKit/network/IOEthernetInterface.h>
#include <Airport/Apple80211.h>

class AirportAth10k;

// IO80211Interface 是 legacy 路径的 BSD ifnet 载体。
// EAPOL 必须走 IO80211Interface::inputPacket，否则 airportd 收不到四次握手帧。
class AirportAth10kInterface : public IO80211Interface {
    OSDeclareDefaultStructors(AirportAth10kInterface)

public:
    bool init(AirportAth10k *controller);

    UInt32 inputPacket(mbuf_t packet, UInt32 length = 0,
                       IOOptionBits options = 0, void *param = nullptr) override;

private:
    AirportAth10k *fController = nullptr;
};