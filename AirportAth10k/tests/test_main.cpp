// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"

int gFailures = 0;

void testScanCache();
void testWmiCodec();
void testWclProtocol();
void testHalRegisters();
void testBmiCodec();
void testBootSequencer();
void testFirmwareProfile();
void testCeRing();
void testHtcCodec();
void testBssParser();
void testFirmwarePlan();
void testWmiReadyEvent();
void testWmiScanEvent();
void testBmiBoot();
void testHtcServices();
void testM3State();
void testRxPaddrHeader();
void testRxPaddrHeaderFlags();
void testRxPaddrDiscardDecision();
void testRxDecapFormat();
void testRxMsduBoundary();
void testRxAMSDUGroup();
void testRxPayloadWindow();
void testRxOwnership();
void testPeerMapTracker();

int main() {
    RUN_TEST(testScanCache);
    RUN_TEST(testWmiCodec);
    RUN_TEST(testWclProtocol);
    RUN_TEST(testHalRegisters);
    RUN_TEST(testBmiCodec);
    RUN_TEST(testBootSequencer);
    RUN_TEST(testFirmwareProfile);
    RUN_TEST(testCeRing);
    RUN_TEST(testHtcCodec);
    RUN_TEST(testBssParser);
    RUN_TEST(testFirmwarePlan);
    RUN_TEST(testWmiReadyEvent);
    RUN_TEST(testWmiScanEvent);
    RUN_TEST(testBmiBoot);
    RUN_TEST(testHtcServices);
    RUN_TEST(testM3State);
    RUN_TEST(testRxPaddrHeader);
    RUN_TEST(testRxPaddrHeaderFlags);
    RUN_TEST(testRxPaddrDiscardDecision);
    RUN_TEST(testRxDecapFormat);
    RUN_TEST(testRxMsduBoundary);
    RUN_TEST(testRxAMSDUGroup);
    RUN_TEST(testRxPayloadWindow);
    RUN_TEST(testRxOwnership);
    RUN_TEST(testPeerMapTracker);

    if (gFailures == 0) {
        printf("PASS: all tests\n");
        return 0;
    }
    printf("FAIL: %d assertion(s)\n", gFailures);
    return 1;
}