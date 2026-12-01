// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kHtcServices.hpp"

using namespace Ath10kCore;

void testHtcServices() {
    HtcServices services;
    CHECK(services.init(4));
    CHECK_EQ(services.count(), 0u);
    CHECK(!services.hasWmi());

    Htc::ServiceInfo wmi{};
    wmi.serviceId = kSvcWMIControl;
    wmi.status = Htc::kServiceStatusSuccess;
    wmi.endpoint = 2;
    wmi.maxMessageSize = 1784;
    wmi.connected = true;
    CHECK(services.add(wmi));
    CHECK(services.hasWmi());
    CHECK_EQ(services.endpoint(kSvcWMIControl), 2u);
    CHECK_EQ(services.maxMessage(kSvcWMIControl), 1784u);

    Htc::ServiceInfo htt{};
    htt.serviceId = kSvcHTTData;
    htt.status = Htc::kServiceStatusSuccess;
    htt.endpoint = 1;
    htt.maxMessageSize = 1784;
    htt.connected = true;
    CHECK(services.add(htt));
    CHECK(services.hasHtt());
    CHECK_EQ(services.count(), 2u);

    CHECK(!services.add(htt)); // duplicate
    Htc::ServiceInfo bad = htt;
    bad.serviceId = 0x200;
    bad.endpoint = 4;
    CHECK(!services.add(bad)); // endpoint >= maxEndpoints
    bad.endpoint = 0;
    CHECK(!services.add(bad));
    bad.endpoint = 1;
    bad.connected = false;
    CHECK(!services.add(bad));
    bad.connected = true;
    bad.maxMessageSize = 0;
    CHECK(!services.add(bad));

    CHECK(services.find(0x999) == nullptr);
    CHECK_EQ(services.endpoint(0x999), 0xff);
    CHECK_EQ(services.maxMessage(0x999), 0u);

    CHECK(!services.init(0));
    CHECK(!services.init(33));
}
