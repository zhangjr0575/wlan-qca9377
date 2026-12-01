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

    if (gFailures == 0) {
        printf("PASS: all tests\n");
        return 0;
    }
    printf("FAIL: %d assertion(s)\n", gFailures);
    return 1;
}