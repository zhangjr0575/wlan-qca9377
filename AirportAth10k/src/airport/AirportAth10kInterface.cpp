// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "AirportAth10kInterface.hpp"
#include "AirportAth10k.hpp"

#include <sys/kpi_mbuf.h>
#include <net/ethernet.h>

#define super IO80211Interface
OSDefineMetaClassAndStructors(AirportAth10kInterface, IO80211Interface);

bool AirportAth10kInterface::init(AirportAth10k *controller) {
    if (!controller) return false;
    if (!super::init(controller)) return false;
    fController = controller;
    return true;
}

UInt32 AirportAth10kInterface::inputPacket(mbuf_t packet, UInt32 length,
                                           IOOptionBits options, void *param) {
    if (!packet) return 0;
    const UInt32 len = length ? length : static_cast<UInt32>(mbuf_len(packet));
    const void *data = mbuf_data(packet);
    if (data && len >= sizeof(ether_header)) {
        const ether_header *eh = static_cast<const ether_header *>(data);
        if (eh->ether_type == htons(ETHERTYPE_PAE)) {
            // EAPOL 交给 IO80211Interface，airportd/内核 RSN 需要它。
            return IO80211Interface::inputPacket(packet, len, options, param);
        }
    }
    return IOEthernetInterface::inputPacket(packet, len, options, param);
}