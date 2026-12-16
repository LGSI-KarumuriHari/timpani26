// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

// Host unit tests for timpani-n/src/dmiss_report_gate.h: one DMISS report
// per workload, shared by the TT path (FaultMonitor) and the L2 path
// (EvtRuntime).

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "dmiss_report_gate.h"

namespace {

using timpani::node::DmissReportGate;

constexpr uint64_t kWorkload = 0x1111;
constexpr uint64_t kOtherWorkload = 0x2222;
constexpr int kThreads = 8;

TEST(DmissReportGateTest, FirstClaimOfAWorkloadIsGranted)
{
    // Arrange
    DmissReportGate gate;

    // Act
    const bool granted = gate.claim(kWorkload);

    // Assert
    EXPECT_TRUE(granted);
    EXPECT_TRUE(gate.is_reported(kWorkload));
}

TEST(DmissReportGateTest, WorkloadIsNotReportedBeforeAClaim)
{
    DmissReportGate gate;

    EXPECT_FALSE(gate.is_reported(kWorkload));
}

TEST(DmissReportGateTest, SecondClaimOfTheSameWorkloadIsRefused)
{
    // Arrange: the TT path reported the workload
    DmissReportGate gate;
    ASSERT_TRUE(gate.claim(kWorkload));

    // Act: the L2 path asks for the same workload
    const bool granted = gate.claim(kWorkload);

    // Assert
    EXPECT_FALSE(granted);
}

TEST(DmissReportGateTest, WorkloadsAreGatedIndependently)
{
    // Arrange
    DmissReportGate gate;
    ASSERT_TRUE(gate.claim(kWorkload));

    // Act
    const bool granted = gate.claim(kOtherWorkload);

    // Assert
    EXPECT_TRUE(granted);
}

TEST(DmissReportGateTest, ResetOpensEveryWorkloadAgain)
{
    // Arrange
    DmissReportGate gate;
    ASSERT_TRUE(gate.claim(kWorkload));
    ASSERT_TRUE(gate.claim(kOtherWorkload));

    // Act: a new table starts a fresh monitoring cycle
    gate.reset();

    // Assert
    EXPECT_FALSE(gate.is_reported(kWorkload));
    EXPECT_TRUE(gate.claim(kWorkload));
    EXPECT_TRUE(gate.claim(kOtherWorkload));
}

TEST(DmissReportGateTest, ConcurrentClaimsOfOneWorkloadGrantExactlyOne)
{
    // Arrange
    DmissReportGate gate;
    std::atomic<int> granted{0};
    std::vector<std::thread> threads;

    // Act: the TT and the L2 thread may ask at the same moment
    for (int i = 0; i < kThreads; ++i)
        threads.emplace_back([&gate, &granted] {
            if (gate.claim(kWorkload)) ++granted;
        });
    for (auto& t : threads) t.join();

    // Assert
    EXPECT_EQ(granted.load(), 1);
}

}  // namespace
