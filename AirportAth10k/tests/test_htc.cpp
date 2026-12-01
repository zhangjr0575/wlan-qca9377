// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kHtcCodec.hpp"

using namespace Ath10kCore;

void testHtcCodec() {
    uint8_t frame[64];
    zeroBytes(frame, sizeof(frame));

    CHECK_EQ(Htc::buildSetupCompleteEx(frame, sizeof(frame), 3), 20u);
    Htc::Header h{};
    CHECK(Htc::parseHeader(frame, 20, h));
    CHECK_EQ(h.endpoint, 0);
    CHECK_EQ(h.payloadLength, 12u);
    CHECK_EQ(h.trailerLength, 0u);
    CHECK_EQ(readLe16(frame + 8), Htc::kMessageSetupCompleteEx);
    CHECK_EQ(frame[16], 3);

    CHECK_EQ(Htc::buildConnectService(frame, sizeof(frame), 1, Htc::kConnectFlagDisableCreditFlow), 16u);
    CHECK(Htc::parseHeader(frame, 16, h));
    CHECK_EQ(h.payloadLength, 8u);
    CHECK_EQ(readLe16(frame + 8), Htc::kMessageConnectService);
    CHECK_EQ(readLe16(frame + 10), 1u);
    CHECK_EQ(readLe16(frame + 12), Htc::kConnectFlagDisableCreditFlow);

    // CONNECT_SERVICE_RESPONSE
    zeroBytes(frame, sizeof(frame));
    frame[0] = 0;
    writeLe16(frame + 2, 8);
    writeLe16(frame + 8, Htc::kMessageConnectServiceResponse);
    writeLe16(frame + 10, 1);
    frame[12] = Htc::kServiceStatusSuccess;
    frame[13] = 1;
    writeLe16(frame + 14, 2048);
    Htc::ServiceInfo service{};
    const char *err = Htc::parseConnectServiceResponse(frame, 16, 1, 8, service);
    CHECK(err == nullptr);
    CHECK(service.connected);
    CHECK_EQ(service.serviceId, 1u);
    CHECK_EQ(service.endpoint, 1u);
    CHECK_EQ(service.maxMessageSize, 2048u);

    frame[12] = 1; // rejected
    err = Htc::parseConnectServiceResponse(frame, 16, 1, 8, service);
    CHECK(err != nullptr);
    CHECK(!service.connected);
    frame[12] = 0;
    frame[13] = 0; // invalid endpoint
    err = Htc::parseConnectServiceResponse(frame, 16, 1, 8, service);
    CHECK(err != nullptr);
    frame[13] = 1;
    err = Htc::parseConnectServiceResponse(frame, 16, 2, 8, service);
    CHECK(err != nullptr);

    // HTC READY (extended 12-byte body)
    zeroBytes(frame, sizeof(frame));
    frame[0] = 0;
    writeLe16(frame + 2, 12);
    writeLe16(frame + 8, Htc::kMessageReady);
    writeLe16(frame + 10, 32);   // credits
    writeLe16(frame + 12, 256);  // credit size
    frame[14] = 4;               // max endpoints
    frame[16] = 1;               // HTC version
    frame[17] = 3;               // max bundle messages
    writeLe16(frame + 18, 512);  // alt data credit size
    Htc::ReadyInfo ready{};
    err = Htc::parseReady(frame, 20, ready);
    CHECK(err == nullptr);
    CHECK_EQ(ready.credits, 32u);
    CHECK_EQ(ready.creditSize, 256u);
    CHECK_EQ(ready.maxEndpoints, 4u);
    CHECK(ready.extended);
    CHECK_EQ(ready.version, 1u);
    CHECK_EQ(ready.maxBundleMessages, 3u);
    CHECK_EQ(ready.altDataCreditSize, 512u);

    // 非扩展 READY：body 8 字节
    zeroBytes(frame, sizeof(frame));
    frame[0] = 0;
    writeLe16(frame + 2, 8);
    writeLe16(frame + 8, Htc::kMessageReady);
    writeLe16(frame + 10, 8);
    writeLe16(frame + 12, 128);
    frame[14] = 2;
    err = Htc::parseReady(frame, 16, ready);
    CHECK(err == nullptr);
    CHECK(!ready.extended);

    // 错误 message
    writeLe16(frame + 8, 99);
    err = Htc::parseReady(frame, 16, ready);
    CHECK(err != nullptr);
    writeLe16(frame + 8, Htc::kMessageReady);
    // 零 credits
    writeLe16(frame + 10, 0);
    err = Htc::parseReady(frame, 16, ready);
    CHECK(err != nullptr);

    // HTC credit：参考实现 credits=2 / size=1792 / max message=1784
    Htc::CreditState credit;
    CHECK(credit.init(2, 1792, 2));
    CHECK(credit.reserve(1784));
    CHECK_EQ(credit.available, 1u);
    CHECK_EQ(credit.outstanding, 1u);
    CHECK(credit.reserve(1784));
    CHECK_EQ(credit.available, 0u);
    CHECK(!credit.reserve(1));
    CHECK(!credit.giveBack(1, 1)); // wrong endpoint
    CHECK(credit.giveBack(2, 2));
    CHECK_EQ(credit.available, 2u);
    CHECK_EQ(credit.outstanding, 0u);
    CHECK(!credit.giveBack(2, 1));
    CHECK(!credit.init(0, 1792, 2));
    CHECK(!credit.init(2, 0, 2));

    // trailer 标志但长度不足
    zeroBytes(frame, sizeof(frame));
    frame[0] = 0;
    frame[1] = Htc::kTrailerPresent;
    frame[4] = 2;
    writeLe16(frame + 2, 8);
    CHECK(!Htc::parseHeader(frame, 16, h));
}
