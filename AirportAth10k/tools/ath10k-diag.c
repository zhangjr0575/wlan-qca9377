// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <IOKit/IOKitLib.h>
#include "Ath10kConnectRequest.hpp"

static uint32_t commandFor(const char *s) {
    if (!strcmp(s, "status")) return 0;
    if (!strcmp(s, "echo")) return 1;
    if (!strcmp(s, "wmi-init")) return 2;
    if (!strcmp(s, "scan")) return 3;
    if (!strcmp(s, "htt-version")) return 4;
    if (!strcmp(s, "htt-rx")) return 5;
    if (!strcmp(s, "prepare")) return 6;
    if (!strcmp(s, "vdev-create")) return 7;
    if (!strcmp(s, "vdev-start")) return 8;
    if (!strcmp(s, "peer-create")) return 9;
    if (!strcmp(s, "auth")) return 18;
    if (!strcmp(s, "auth-wait")) return 19;
    if (!strcmp(s, "assoc")) return 20;
    if (!strcmp(s, "assoc-wait")) return 21;
    if (!strcmp(s, "peer-assoc")) return 22;
    if (!strcmp(s, "vdev-up")) return 23;
    if (!strcmp(s, "eapol-scan")) return 24;
    if (!strcmp(s, "wpa2")) return 25;
    if (!strcmp(s, "crypto-test")) return 26;
    if (!strncmp(s, "target", 6)) {
        const int index = atoi(s + 6);
        if (index >= 0 && index < 8) return (uint32_t)(10 + index);
    }
    return (uint32_t)strtoul(s, NULL, 0);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <status|echo|0|1>\n", argv[0]);
        return 2;
    }
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("Ath10kPciDevice"));
    if (!service) {
        fprintf(stderr, "Ath10kPciDevice not found\n");
        return 1;
    }
    io_connect_t connection = 0;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceOpen failed: 0x%x\n", kr);
        return 1;
    }
    uint64_t input = commandFor(argv[1]);
    uint64_t output = 0;
    uint32_t outputCount = 1;
    if (!strcmp(argv[1], "connect")) {
        if (argc < 3 || strlen(argv[2]) > 32) {
            fprintf(stderr, "usage: %s connect <ssid> [password]\n", argv[0]);
            IOServiceClose(connection);
            return 2;
        }
        Ath10kConnectRequest request = {0};
        strncpy(request.ssid, argv[2], sizeof(request.ssid) - 1);
        if (argc >= 4) strncpy(request.password, argv[3], sizeof(request.password) - 1);
        kr = IOConnectCallMethod(connection, 1, NULL, 0, &request, sizeof(request),
                                 &output, &outputCount, NULL, NULL);
    } else {
        kr = IOConnectCallScalarMethod(connection, 0, &input, 1, &output, &outputCount);
    }
    IOServiceClose(connection);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOConnectCallScalarMethod failed: 0x%x\n", kr);
        return 1;
    }
    printf("command=%s result=%llu\n", argv[1], (unsigned long long)output);
    return output ? 0 : 1;
}
