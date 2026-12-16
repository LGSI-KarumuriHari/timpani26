// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

// Feature 008 P1: the hand-over ring of the SOME/IP sample
// (examples/someip/include/spsc_ring.h). A real-time thread pushes one
// record per Job and a normal thread prints it, so push must never block.
// Single-threaded and deterministic, except one short two-thread drain test.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "spsc_ring.h"

namespace {

struct Rec {
    uint32_t seq;
    double value;
};

using Ring = SpscRing<Rec>;

Rec MakeRec(uint32_t seq) { return Rec{seq, seq * 0.5}; }

// Pushes @n records numbered from @first; returns how many were accepted.
uint32_t PushRange(Ring& ring, uint32_t first, uint32_t n)
{
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (ring.push(MakeRec(first + i))) ++accepted;
    return accepted;
}

std::vector<uint32_t> PopAll(Ring& ring)
{
    std::vector<uint32_t> seqs;
    Rec rec{};
    while (ring.pop(&rec)) seqs.push_back(rec.seq);
    return seqs;
}

std::vector<uint32_t> Range(uint32_t first, uint32_t n)
{
    std::vector<uint32_t> seqs;
    for (uint32_t i = 0; i < n; ++i) seqs.push_back(first + i);
    return seqs;
}

TEST(SpscRingTest, CapacityIs64Records) { EXPECT_EQ(Ring::kCapacity, 64U); }

TEST(SpscRingTest, EmptyRingPopsNothing)
{
    Ring ring;
    Rec rec{7, 1.0};

    EXPECT_FALSE(ring.pop(&rec));
    EXPECT_EQ(rec.seq, 7U);
    EXPECT_EQ(ring.dropped(), 0U);
}

TEST(SpscRingTest, PopsRecordsInPushOrder)
{
    Ring ring;

    ASSERT_EQ(PushRange(ring, 100, 5), 5U);
    Rec rec{};
    ASSERT_TRUE(ring.pop(&rec));
    EXPECT_EQ(rec.seq, 100U);
    EXPECT_DOUBLE_EQ(rec.value, 50.0);
    EXPECT_EQ(PopAll(ring), Range(101, 4));
}

TEST(SpscRingTest, FullRingDropsNewRecordsAndCountsThem)
{
    Ring ring;

    EXPECT_EQ(PushRange(ring, 0, Ring::kCapacity), Ring::kCapacity);
    EXPECT_FALSE(ring.push(MakeRec(1000)));
    EXPECT_FALSE(ring.push(MakeRec(1001)));
    EXPECT_EQ(ring.dropped(), 2U);
    // The records already in the ring are kept; the new ones are lost.
    EXPECT_EQ(PopAll(ring), Range(0, Ring::kCapacity));
}

TEST(SpscRingTest, AcceptsAgainAfterAPopFreesASlot)
{
    Ring ring;
    Rec rec{};

    PushRange(ring, 0, Ring::kCapacity + 1);
    ASSERT_TRUE(ring.pop(&rec));
    EXPECT_TRUE(ring.push(MakeRec(500)));
    EXPECT_EQ(ring.dropped(), 1U);
    std::vector<uint32_t> want = Range(1, Ring::kCapacity - 1);
    want.push_back(500);
    EXPECT_EQ(PopAll(ring), want);
}

TEST(SpscRingTest, KeepsOrderAcrossManyWrapArounds)
{
    Ring ring;
    uint32_t next = 0;

    // 40 records per round: the slot index wraps in most rounds.
    for (uint32_t round = 0; round < 10; ++round) {
        ASSERT_EQ(PushRange(ring, next, 40), 40U);
        ASSERT_EQ(PopAll(ring), Range(next, 40)) << "round " << round;
        next += 40;
    }
    EXPECT_EQ(ring.dropped(), 0U);
}

TEST(SpscRingTest, DrainHandlesEveryRecordThenStops)
{
    Ring ring;
    std::atomic<bool> stop{true};  // set before: drain must still empty it
    std::vector<uint32_t> seen;

    PushRange(ring, 10, 3);
    spsc_drain_until_stopped(ring, stop,
                             [&seen](const Rec& r) { seen.push_back(r.seq); });
    EXPECT_EQ(seen, Range(10, 3));
    Rec rec{};
    EXPECT_FALSE(ring.pop(&rec));
}

TEST(SpscRingTest, DrainKeepsPollingUntilStopIsSet)
{
    Ring ring;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> seen_count{0};
    std::vector<uint32_t> seen;  // written by the helper only
    std::thread helper([&] {
        spsc_drain_until_stopped(ring, stop, [&](const Rec& r) {
            seen.push_back(r.seq);
            seen_count.store(static_cast<uint32_t>(seen.size()));
        });
    });

    PushRange(ring, 20, 3);
    const auto give_up =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (seen_count.load() < 3 && std::chrono::steady_clock::now() < give_up)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    PushRange(ring, 23, 1);
    stop.store(true);
    helper.join();

    EXPECT_EQ(seen, Range(20, 4));
}

}  // namespace
