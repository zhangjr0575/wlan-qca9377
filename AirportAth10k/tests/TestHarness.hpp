// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdio.h>

extern int gFailures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            ++gFailures;                                                   \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                     \
    do {                                                                   \
        const auto _a = (a);                                               \
        const auto _b = (b);                                               \
        if (!(_a == _b)) {                                                 \
            printf("FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__,      \
                   __LINE__, #a, #b, (long long)_a, (long long)_b);        \
            ++gFailures;                                                   \
        }                                                                  \
    } while (0)

#define RUN_TEST(fn)                                                       \
    do {                                                                   \
        printf("RUN  %s\n", #fn);                                          \
        fn();                                                              \
    } while (0)