// SPDX-License-Identifier: GPL-3.0-or-later
#include "TestHarness.hpp"
#include "Ath10kCeRing.hpp"

using namespace Ath10kCore;

void testCeRing() {
    Reg::CeDescriptor src[8];
    SourceRing ring;
    CHECK(ring.init(src, 8));
    CHECK(ring.empty());
    CHECK_EQ(ring.count(), 0u);
    CHECK(ring.enqueue(0x1000, 128, Reg::kCeDescriptorFlagsAnonymous));
    CHECK_EQ(ring.count(), 1u);
    CHECK_EQ(ring.writeIndex(), 1u);
    CHECK_EQ(src[0].address, 0x1000u);
    CHECK_EQ(src[0].nbytes, 128u);
    CHECK_EQ(src[0].flags, 0xfffcu);

    for (unsigned i = 1; i < 8; ++i)
        CHECK(ring.enqueue(0x1000 + i, 64, 0));
    CHECK(ring.full());
    CHECK(!ring.enqueue(0x2000, 64, 0));

    CHECK(ring.setDeviceReadIndex(4));
    CHECK_EQ(ring.count(), 4u);
    CHECK(!ring.empty());
    CHECK(ring.setDeviceReadIndex(0));
    CHECK_EQ(ring.count(), 0u);
    CHECK(ring.empty());
    CHECK(!ring.setDeviceReadIndex(9));
    CHECK(!ring.init(src, 7)); // 非 2 的幂

    Reg::CeDescriptor dst[4];
    DestinationRing dring;
    CHECK(dring.init(dst, 4));
    CHECK(dring.empty());
    CHECK(dring.peek() == nullptr);
    dst[0] = {0x2000, 256, 0xfffcu};
    dst[1] = {0x2100, 128, 0xfffcu};
    CHECK(dring.setDeviceWriteIndex(2));
    CHECK_EQ(dring.count(), 2u);
    const Reg::CeDescriptor *d = dring.peek();
    CHECK(d != nullptr);
    CHECK_EQ(d->address, 0x2000u);
    CHECK(dring.consume());
    d = dring.peek();
    CHECK(d != nullptr);
    CHECK_EQ(d->address, 0x2100u);
    CHECK(dring.consume());
    CHECK(dring.empty());
    CHECK(dring.peek() == nullptr);
    CHECK(!dring.setDeviceWriteIndex(5));
}
