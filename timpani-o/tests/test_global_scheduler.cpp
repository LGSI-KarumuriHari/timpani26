/*
 * SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
 * SPDX-License-Identifier: MIT
 */

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "../src/global_scheduler.h"
#include "../src/node_config.h"

class GlobalSchedulerTest : public ::testing::Test {
protected:
    void SetUp() override {
        node_config_manager_ = std::make_shared<NodeConfigManager>();
        scheduler_ = std::make_unique<GlobalScheduler>(node_config_manager_);
    }

    void SetAvailableCpus(const std::string& node_id, const std::vector<int>& cpus) {
        NodeConfig cfg;
        cfg.name = node_id;
        cfg.available_cpus = cpus;
        node_config_manager_->AddNodeConfig(cfg);
    }

    ClassifiedTask MakeTtTask(const std::string& wl_id,
                              const std::string& task_id,
                              uint32_t period_us,
                              uint32_t wcet_us,
                              uint32_t deadline_us = 0) {
        ClassifiedTask t;
        t.workload_id = wl_id;
        t.task_id     = task_id;
        t.mechanism   = Mechanism::TT;
        t.period_us   = period_us;
        t.wcet_us     = wcet_us;
        t.deadline_us = (deadline_us > 0) ? deadline_us : period_us;
        t.assigned_cpu = -1;
        return t;
    }

    ClassifiedTask MakeCbsTask(const std::string& wl_id,
                               const std::string& task_id,
                               uint32_t mit_us,
                               uint32_t wcet_us,
                               uint32_t deadline_us = 0) {
        ClassifiedTask t;
        t.workload_id = wl_id;
        t.task_id     = task_id;
        t.mechanism   = Mechanism::CBS;
        t.period_us   = mit_us;
        t.wcet_us     = wcet_us;
        t.deadline_us = (deadline_us > 0) ? deadline_us : mit_us;
        t.assigned_cpu = -1;
        return t;
    }

    bool IsSuccess(const ScheduleResult& result) {
        return std::holds_alternative<timpani::node::v1::HierarchicalScheduleTable>(result);
    }

    const timpani::node::v1::HierarchicalScheduleTable& GetTable(
        const ScheduleResult& result) {
        return std::get<timpani::node::v1::HierarchicalScheduleTable>(result);
    }

    const InfeasibleError& GetError(const ScheduleResult& result) {
        return std::get<InfeasibleError>(result);
    }

    std::shared_ptr<NodeConfigManager> node_config_manager_;
    std::unique_ptr<GlobalScheduler> scheduler_;
};

// ─── 1. Classification & Basic Schedule Generation ──────────────────────────

TEST_F(GlobalSchedulerTest, SingleTtTaskProducesTable) {
    SetAvailableCpus("node1", {2});
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("brake", "brake_ctrl", 10000, 2000, 5000)
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.node_id(), "node1");
    EXPECT_EQ(table.partitions_size(), 1);
}

TEST_F(GlobalSchedulerTest, SingleCbsTaskProducesTable) {
    SetAvailableCpus("node1", {2});
    std::vector<ClassifiedTask> tasks = {
        MakeCbsTask("lidar", "lidar_main", 5000, 2000, 5000)
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.partitions_size(), 1);

    bool has_cbs = false;
    for (int p = 0; p < table.partitions_size(); ++p) {
        for (int l = 0; l < table.partitions(p).layers_size(); ++l) {
            if (table.partitions(p).layers(l).cbs_entries_size() > 0) {
                has_cbs = true;
            }
        }
    }
    EXPECT_TRUE(has_cbs);
}

TEST_F(GlobalSchedulerTest, EmptyTasksReturnsEmptyTable) {
    std::vector<ClassifiedTask> tasks;
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    const auto& table = GetTable(result);
    EXPECT_EQ(table.partitions_size(), 0);
}

TEST_F(GlobalSchedulerTest, UnconfiguredNodeFallsBackToDefaultCpus) {
    // Without calling SetAvailableCpus(), GlobalScheduler falls back to [2, 3].
    // Compatible TT workloads pack onto the highest available CPU (CPU 3).
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_a", "task_a", 10000, 2000, 5000),
        MakeTtTask("wl_b", "task_b", 10000, 2000, 5000),
    };
    auto result = scheduler_->generate_schedule("unconfigured_node", tasks);
    ASSERT_TRUE(IsSuccess(result));
    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 1);
    ASSERT_EQ(table.partitions(0).cpuset().cpus_size(), 1);
    EXPECT_EQ(table.partitions(0).cpuset().cpus(0), 3u);
    ASSERT_EQ(table.partitions(0).layers_size(), 1);
    EXPECT_EQ(table.partitions(0).layers(0).tt_slots_size(), 2);
}

// ─── 2. Harmonic Period Validation ──────────────────────────────────────────

TEST_F(GlobalSchedulerTest, HarmonicPeriodsSucceed) {
    SetAvailableCpus("node1", {2});
    // 5ms, 10ms, 20ms are harmonic (5 | 10, 5 | 20, 10 | 20)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl1", "t1", 5000, 500, 5000),
        MakeTtTask("wl1", "t2", 10000, 1000, 10000),
        MakeTtTask("wl1", "t3", 20000, 1000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    EXPECT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, NonHarmonicPeriodsReturnError) {
    SetAvailableCpus("node1", {2});
    // 7ms and 10ms are not harmonic
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl1", "t1", 7000, 500, 7000),
        MakeTtTask("wl1", "t2", 10000, 1000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::NonHarmonicPeriod);
}

// ─── 3. TT Slot Placement & DM Ordering ─────────────────────────────────────

TEST_F(GlobalSchedulerTest, TtSlotOffsetsMatchPeriod) {
    SetAvailableCpus("node1", {2});
    // Two harmonic tasks on same CPU: fast (period=10ms, wcet=2ms), slow (period=20ms, wcet=2ms)
    // Hyperperiod = 20ms -> fast repeats twice at offsets 0us and 10000us.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl1", "t_fast", 10000, 2000, 5000),
        MakeTtTask("wl1", "t_slow", 20000, 2000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.hyperperiod_us(), 20000u);
    ASSERT_EQ(table.partitions_size(), 1);

    const auto& layer = table.partitions(0).layers(0);
    ASSERT_EQ(layer.tt_slots_size(), 3);

    std::vector<uint32_t> fast_offsets;
    std::vector<uint32_t> slow_offsets;
    for (int i = 0; i < layer.tt_slots_size(); ++i) {
        const auto& slot = layer.tt_slots(i);
        if (slot.task_id() == "t_fast") {
            fast_offsets.push_back(slot.offset_us());
            EXPECT_EQ(slot.duration_us(), 2000u);
        } else if (slot.task_id() == "t_slow") {
            slow_offsets.push_back(slot.offset_us());
            EXPECT_EQ(slot.duration_us(), 2000u);
        }
    }
    ASSERT_EQ(fast_offsets.size(), 2u);
    EXPECT_EQ(fast_offsets[0], 0u);
    EXPECT_EQ(fast_offsets[1], 10000u);
    ASSERT_EQ(slow_offsets.size(), 1u);
    EXPECT_EQ(slow_offsets[0], 2000u);
}

TEST_F(GlobalSchedulerTest, DmOrderingShorterDeadlineFirst) {
    SetAvailableCpus("node1", {2});
    // Two tasks in same workload: brake(deadline=5ms), steer(deadline=10ms)
    // DM ordering: brake gets placed first at offset 0
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl1", "steer_ctrl", 10000, 2000, 10000),
        MakeTtTask("wl1", "brake_ctrl", 10000, 2000, 5000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 1);
    const auto& layer = table.partitions(0).layers(0);
    ASSERT_EQ(layer.tt_slots_size(), 2);
    EXPECT_EQ(layer.tt_slots(0).task_id(), "brake_ctrl");
    EXPECT_EQ(layer.tt_slots(0).offset_us(), 0u);
    EXPECT_EQ(layer.tt_slots(1).task_id(), "steer_ctrl");
    EXPECT_EQ(layer.tt_slots(1).offset_us(), 2000u);
}

TEST_F(GlobalSchedulerTest, TtSlotConflictWhenDeadlineTightRejected)
{
    SetAvailableCpus("node1", {2});
    // Single CPU: U_tt = 0.15 + 0.15 = 0.30 <= 0.78, but wl_2 (D=5ms) cannot
    // fit after wl_1 (C=3ms) -> 3ms + 3ms = 6ms > 5ms.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "t1", 20000, 3000, 4000),
        MakeTtTask("wl_2", "t2", 20000, 3000, 5000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::TtSlotConflict);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, MultipleTtWorkloadsWithinDeadlinesNoSlotConflict)
{
    SetAvailableCpus("node1", {2});
    // Single CPU: three TT workloads pack cleanly in DM order [0,2ms),
    // [2ms,4ms), [4ms,6ms).
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_c", "tc", 20000, 2000, 8000),
        MakeTtTask("wl_a", "ta", 20000, 2000, 4000),
        MakeTtTask("wl_b", "tb", 20000, 2000, 6000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 1);
    const auto& layer = table.partitions(0).layers(0);
    ASSERT_EQ(layer.tt_slots_size(), 3);
    EXPECT_EQ(layer.tt_slots(0).task_id(), "ta");
    EXPECT_EQ(layer.tt_slots(0).offset_us(), 0u);
    EXPECT_EQ(layer.tt_slots(1).task_id(), "tb");
    EXPECT_EQ(layer.tt_slots(1).offset_us(), 2000u);
    EXPECT_EQ(layer.tt_slots(2).task_id(), "tc");
    EXPECT_EQ(layer.tt_slots(2).offset_us(), 4000u);
}

// ─── 4. Gap Extraction & CBS Allocation ─────────────────────────────────────

TEST_F(GlobalSchedulerTest, NoTtSlotsProducesFullGap) {
    SetAvailableCpus("node1", {2});
    // CBS-only workload → entire hyperperiod is a gap
    std::vector<ClassifiedTask> tasks = {
        MakeCbsTask("lidar", "lidar_main", 5000, 1000, 5000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, CbsWithinBudgetSucceeds) {
    SetAvailableCpus("node1", {2});
    // Single CPU: TT 20% + CBS 30% + overhead 2% = 52% <= 80%
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("brake", "brake_ctrl", 10000, 2000, 5000),   // U=0.20
        MakeCbsTask("lidar", "lidar_main", 10000, 3000, 10000), // U=0.30
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    EXPECT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, CbsExceedingBandwidthFails) {
    SetAvailableCpus("node1", {2, 3});
    // CBS_U = 0.85 > 0.80 - 0.02 = 0.78 → must fail
    std::vector<ClassifiedTask> tasks = {
        MakeCbsTask("wl2", "cbs1", 10000, 8500, 10000),  // U=0.85
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
}

// ─── 5. Single-CPU Utilization Admissibility & Edge Cases (Issue #68) ───────

TEST_F(GlobalSchedulerTest, SingleCpuTtMaxUtilization100PercentRejected) {
    SetAvailableCpus("node1", {2});
    // Single TT task with 100% utilization (runtime == period == 20000us)
    // U_tt = 1.0 > 0.78 bound -> Must be rejected with UtilizationExceeded
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_max", "task_100", 20000, 20000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, SingleCpuTtUtilizationAboveBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Single TT task with U_tt = 0.80 (+0.02 overhead = 0.82 > 0.80)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_over", "task_80", 20000, 16000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, SingleCpuTtUtilizationJustAboveBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Edge case: U_tt = 3901 / 5000 = 0.7802 (+0.02 = 0.8002 > 0.80)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_edge", "task_just_over", 50000, 39010, 50000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, SingleCpuTtAtExactBoundAccepted) {
    SetAvailableCpus("node1", {2});
    // U_tt = 39000 / 50000 = 0.78; with U_OVERHEAD = 0.02 -> sum = 0.80 == U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_exact", "task_78", 50000, 39000, 50000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    EXPECT_EQ(GetTable(result).partitions_size(), 1);
}

TEST_F(GlobalSchedulerTest, SingleCpuTtBelowBoundAccepted) {
    SetAvailableCpus("node1", {2});
    // U_tt = 0.50 (wcet 10000, period 20000)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_ok", "task_50", 20000, 10000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, SingleCpuMultipleTtTasksSameWorkloadExceedingBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Same workload with two TT tasks: 0.40 + 0.40 = 0.80 > 0.78
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_same", "tt_1", 10000, 4000, 10000),
        MakeTtTask("wl_same", "tt_2", 10000, 4000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, SingleCpuMultipleTtWorkloadsExceedingBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Single CPU [2]: two TT workloads (0.40 + 0.40 = 0.80 > 0.78)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "tt_1", 10000, 4000, 10000),
        MakeTtTask("wl_2", "tt_2", 10000, 4000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, 2);
}

TEST_F(GlobalSchedulerTest, SingleCpuCombinedTtAndCbsAtExactBoundAccepted) {
    SetAvailableCpus("node1", {2});
    // Single CPU [2]: U_tt=0.50, U_cbs=0.28, U_overhead=0.02 -> sum=0.80 == U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt", "tt_50", 20000, 10000, 20000),
        MakeCbsTask("wl_cbs", "cbs_28", 10000, 2800, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    EXPECT_EQ(GetTable(result).partitions_size(), 1);
}

TEST_F(GlobalSchedulerTest, SingleCpuCombinedTtAndCbsAboveBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Single CPU [2]: U_tt=0.50, U_cbs=0.29, U_overhead=0.02 -> sum=0.81 > U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt", "tt_50", 20000, 10000, 20000),
        MakeCbsTask("wl_cbs", "cbs_29", 10000, 2900, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
}

TEST_F(GlobalSchedulerTest, SingleCpuCbsOnlyAtExactBoundAccepted) {
    SetAvailableCpus("node1", {2});
    // Single CPU [2]: U_cbs=0.78, U_overhead=0.02 -> sum=0.80 == U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeCbsTask("wl_cbs", "cbs_78", 50000, 39000, 50000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, SingleCpuCbsOnlyAboveBoundRejected) {
    SetAvailableCpus("node1", {2});
    // Single CPU [2]: U_cbs=0.79, U_overhead=0.02 -> sum=0.81 > U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeCbsTask("wl_cbs", "cbs_79", 10000, 7900, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
}

// ─── 6. Multi-CPU Utilization, Topology & Hyperperiod Tests ─────────────────

TEST_F(GlobalSchedulerTest, MultiCpuTtDifferentPeriodsUnrollAcrossGlobalHyperperiod) {
    SetAvailableCpus("node1", {2, 3});
    // Workload 1: tt_task1 (period=20ms, wcet=10ms, deadline=18ms) -> U_tt=0.50
    // Workload 2: tt_task2 (period=40ms, wcet=2ms,  deadline=4ms)  -> U_tt=0.05
    // Both are harmonic and fit on CPU 3 (0.55 <= 0.78); DM places tt_task2 at
    // 0us and tt_task1 at 2000us and 20000us across hyperperiod 40ms.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("fcw_producer_tt",  "tt_task1", 20000, 10000, 18000),
        MakeTtTask("fcw_producer_tt2", "tt_task2", 40000,  2000,  4000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.hyperperiod_us(), 40000u);
    ASSERT_EQ(table.partitions_size(), 1);

    const auto& part = table.partitions(0);
    ASSERT_GT(part.cpuset().cpus_size(), 0);
    EXPECT_EQ(part.cpuset().cpus(0), 3u);

    int total_tt = 0;
    std::vector<uint32_t> task1_offsets;
    std::vector<uint32_t> task2_offsets;

    for (int l = 0; l < part.layers_size(); ++l) {
        const auto& layer = part.layers(l);
        for (int s = 0; s < layer.tt_slots_size(); ++s) {
            const auto& slot = layer.tt_slots(s);
            total_tt++;
            if (slot.task_id() == "tt_task1") {
                task1_offsets.push_back(slot.offset_us());
                EXPECT_EQ(slot.duration_us(), 10000u);
            } else if (slot.task_id() == "tt_task2") {
                task2_offsets.push_back(slot.offset_us());
                EXPECT_EQ(slot.duration_us(), 2000u);
            }
        }
    }

    EXPECT_EQ(total_tt, 3);
    ASSERT_EQ(task1_offsets.size(), 2u);
    EXPECT_EQ(task1_offsets[0], 2000u);
    EXPECT_EQ(task1_offsets[1], 20000u);

    ASSERT_EQ(task2_offsets.size(), 1u);
    EXPECT_EQ(task2_offsets[0], 0u);
}

TEST_F(GlobalSchedulerTest,
       MultiCpuTtDifferentPeriodsOnSeparateCpusUnrollAcrossGlobalHyperperiod)
{
    SetAvailableCpus("node1", {2, 3});
    // Each workload has U=0.50 so they cannot pack onto one CPU (1.00 > 0.78).
    // fcw_producer_tt lands on CPU 3 and fcw_producer_tt2 lands on CPU 2,
    // both unrolling across global hyperperiod = LCM(20ms, 40ms) = 40ms.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("fcw_producer_tt", "tt_task1", 20000, 10000, 18000),
        MakeTtTask("fcw_producer_tt2", "tt_task2", 40000, 20000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.hyperperiod_us(), 40000u);
    ASSERT_EQ(table.partitions_size(), 2);

    int total_tt = 0;
    std::vector<uint32_t> cpu2_offsets;
    std::vector<uint32_t> cpu3_offsets;

    for (int p = 0; p < table.partitions_size(); ++p) {
        const auto& part = table.partitions(p);
        ASSERT_GT(part.cpuset().cpus_size(), 0);
        uint32_t cpu = part.cpuset().cpus(0);

        for (int l = 0; l < part.layers_size(); ++l) {
            const auto& layer = part.layers(l);
            for (int s = 0; s < layer.tt_slots_size(); ++s) {
                const auto& slot = layer.tt_slots(s);
                total_tt++;
                if (cpu == 3) {
                    cpu3_offsets.push_back(slot.offset_us());
                    EXPECT_EQ(slot.task_id(), "tt_task1");
                    EXPECT_EQ(slot.duration_us(), 10000u);
                } else if (cpu == 2) {
                    cpu2_offsets.push_back(slot.offset_us());
                    EXPECT_EQ(slot.task_id(), "tt_task2");
                    EXPECT_EQ(slot.duration_us(), 20000u);
                }
            }
        }
    }

    EXPECT_EQ(total_tt, 3);
    ASSERT_EQ(cpu3_offsets.size(), 2u);
    EXPECT_EQ(cpu3_offsets[0], 0u);
    EXPECT_EQ(cpu3_offsets[1], 20000u);

    ASSERT_EQ(cpu2_offsets.size(), 1u);
    EXPECT_EQ(cpu2_offsets[0], 0u);
}

TEST_F(GlobalSchedulerTest, MultiCpuCompatibleTtWorkloadsPackOntoFirstCpu)
{
    SetAvailableCpus("node1", {2, 3});
    // Both workloads (U=0.20 each) fit onto the highest available CPU (CPU 3).
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_a", "task_a", 10000, 2000, 5000),
        MakeTtTask("wl_b", "task_b", 10000, 2000, 5000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 1);
    EXPECT_EQ(table.partitions(0).cpuset().cpus(0), 3u);
    EXPECT_EQ(table.partitions(0).layers(0).tt_slots_size(), 2);
}

TEST_F(GlobalSchedulerTest, MultiCpuThreeCpusThreeWorkloadsAtExactBoundAccepted) {
    SetAvailableCpus("node1", {2, 3, 4});
    // 3 CPUs, 3 TT workloads each at exact bound 0.78 -> all accepted on separate CPUs
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "tt_1", 50000, 39000, 50000),
        MakeTtTask("wl_2", "tt_2", 50000, 39000, 50000),
        MakeTtTask("wl_3", "tt_3", 50000, 39000, 50000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    EXPECT_EQ(GetTable(result).partitions_size(), 3);
}

TEST_F(GlobalSchedulerTest, MultiCpuOneCpuOverloadedRejectsSchedule) {
    SetAvailableCpus("node1", {2, 3});
    // wl_1 fits on CPU 3 (U=0.50); wl_2 (U=0.80 > 0.78) fits neither CPU 3 nor
    // CPU 2.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "tt_1", 20000, 10000, 20000),
        MakeTtTask("wl_2", "tt_2", 20000, 16000, 20000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).cpu, -1);
}

TEST_F(GlobalSchedulerTest, MultiCpuCombinedTtAndCbsAtExactBoundAccepted) {
    SetAvailableCpus("node1", {2, 3});
    // Fill CPU 3 with tt_main (U=0.50) and CPU 2 with tt_other (U=0.78) so CBS
    // is forced onto CPU 3: CPU 3: tt_main (U=0.50), cbs_task (U=0.28) -> sum =
    // 0.50 + 0.28 + 0.02 = 0.80 == U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt2", "tt_main", 20000, 10000, 20000),  // CPU 3 (U=0.50)
        MakeTtTask("wl_tt3", "tt_other", 50000, 39000,
                   50000),  // CPU 2 (U=0.78)
        MakeCbsTask("wl_cbs", "cbs_28", 10000, 2800,
                    10000),  // Must go to CPU 3 (0.28 <= 0.28)
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
}

TEST_F(GlobalSchedulerTest, MultiCpuCombinedTtAndCbsAboveBoundRejected) {
    SetAvailableCpus("node1", {2, 3});
    // Fill CPU 3 with tt_main (U=0.50) and CPU 2 with tt_other (U=0.78).
    // On CPU 3: tt_main (U=0.50), cbs_task (U=0.29) -> 0.81 > U_BOUND
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt2", "tt_main", 20000, 10000, 20000),  // CPU 3 (U=0.50)
        MakeTtTask("wl_tt3", "tt_other", 50000, 39000,
                   50000),  // CPU 2 (U=0.78)
        MakeCbsTask("wl_cbs", "cbs_29", 10000, 2900,
                    10000),  // Cannot fit on either CPU
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
}

TEST_F(GlobalSchedulerTest, MultiCpuFourCpusMixedTtAndCbsDistributed) {
    SetAvailableCpus("node1", {4, 5, 6, 7});
    // 2 compatible TT workloads pack onto CPU 7 (U=0.50); 2 CBS tasks placed on
    // empty CPUs 6 and 5 (worst-fit)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt1", "tt_1", 10000, 3000, 5000),
        MakeTtTask("wl_tt2", "tt_2", 20000, 4000, 10000),
        MakeCbsTask("wl_cbs1", "cbs_1", 10000, 4000, 10000),
        MakeCbsTask("wl_cbs2", "cbs_2", 10000, 4000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    EXPECT_EQ(GetTable(result).partitions_size(), 3);
}

TEST_F(GlobalSchedulerTest,
       MultiCpuTtWorkloadsPackFirstCpuUntilFullThenOverflowToNext)
{
    SetAvailableCpus("node1", {2, 3, 4});
    // 4 workloads each with U=0.30 (period=10ms, wcet=3ms, deadline=10ms):
    //   wl_1, wl_2 pack onto CPU 4 (U=0.60 <= 0.78)
    //   wl_3 (0.60 + 0.30 = 0.90 > 0.78) overflows to CPU 3 (U=0.30)
    //   wl_4 packs onto CPU 3 (U=0.60 <= 0.78)
    //   CPU 2 remains unused.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "t1", 10000, 3000, 10000),
        MakeTtTask("wl_2", "t2", 10000, 3000, 10000),
        MakeTtTask("wl_3", "t3", 10000, 3000, 10000),
        MakeTtTask("wl_4", "t4", 10000, 3000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 2);

    std::map<uint32_t, std::set<std::string>> tasks_by_cpu;
    for (int p = 0; p < table.partitions_size(); ++p) {
        const auto& part = table.partitions(p);
        uint32_t cpu = part.cpuset().cpus(0);
        for (int s = 0; s < part.layers(0).tt_slots_size(); ++s) {
            tasks_by_cpu[cpu].insert(part.layers(0).tt_slots(s).task_id());
        }
    }

    EXPECT_EQ(tasks_by_cpu.count(2), 0u);
    EXPECT_EQ(tasks_by_cpu[4], (std::set<std::string>{"t1", "t2"}));
    EXPECT_EQ(tasks_by_cpu[3], (std::set<std::string>{"t3", "t4"}));
}

TEST_F(GlobalSchedulerTest,
       MultiCpuTtWorkloadOverflowDueToSlotConflictIssue69Example)
{
    SetAvailableCpus("node1", {2, 3});
    // Issue #69 5-workload example (total U=0.475 <= 0.78, all periods
    // harmonic):
    //   CPU 3 takes A, B, C (U=0.275). D (D=6ms) fails slot placement on CPU 3
    //   because A (0..3ms) and C (3..5ms) leave D ending at 7ms > 6ms, so D
    //   goes to CPU 2. E (D=7ms) also fails slot placement on CPU 3 (would push
    //   B past D=8ms), so E goes to CPU 2.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("fcw_producer_tt", "A", 40000, 3000, 4000),
        MakeTtTask("fcw_producer_tt2", "B", 20000, 2000, 8000),
        MakeTtTask("fcw_producer_tt3", "C", 20000, 2000, 5000),
        MakeTtTask("fcw_producer_tt4", "D", 20000, 2000, 6000),
        MakeTtTask("fcw_producer_tt5", "E", 20000, 2000, 7000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.hyperperiod_us(), 40000u);
    ASSERT_EQ(table.partitions_size(), 2);

    std::map<uint32_t, std::set<std::string>> tasks_by_cpu;
    std::map<uint32_t, int> slots_by_cpu;
    for (int p = 0; p < table.partitions_size(); ++p) {
        const auto& part = table.partitions(p);
        uint32_t cpu = part.cpuset().cpus(0);
        const auto& layer = part.layers(0);
        slots_by_cpu[cpu] = layer.tt_slots_size();
        uint32_t prev_end = 0;
        for (int s = 0; s < layer.tt_slots_size(); ++s) {
            const auto& slot = layer.tt_slots(s);
            tasks_by_cpu[cpu].insert(slot.task_id());
            EXPECT_GE(slot.offset_us(), prev_end);
            prev_end = slot.offset_us() + slot.duration_us();
        }
    }

    EXPECT_EQ(tasks_by_cpu[3], (std::set<std::string>{"A", "B", "C"}));
    EXPECT_EQ(slots_by_cpu[3], 5);
    EXPECT_EQ(tasks_by_cpu[2], (std::set<std::string>{"D", "E"}));
    EXPECT_EQ(slots_by_cpu[2], 4);
}

TEST_F(GlobalSchedulerTest, MultiCpuTtWorkloadOverflowDueToNonHarmonicPeriod)
{
    SetAvailableCpus("node1", {2, 3});
    // Utilization fits one CPU (0.20 + 0.20 = 0.40 <= 0.78), but 7ms and 10ms
    // are non-harmonic so wl_2 overflows from CPU 3 to CPU 2.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "t1", 10000, 2000, 10000),
        MakeTtTask("wl_2", "t2", 7000, 1400, 7000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    ASSERT_EQ(table.partitions_size(), 2);
}

TEST_F(GlobalSchedulerTest, MultiCpuTtWorkloadFitsNoCpuRejectsWholeRequest)
{
    SetAvailableCpus("node1", {2, 3});

    // Case 1: Utilization bound exhausted on every CPU
    {
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_1", "t1", 10000, 5000, 10000),  // U=0.50 -> CPU 3
            MakeTtTask("wl_2", "t2", 10000, 5000, 10000),  // U=0.50 -> CPU 2
            MakeTtTask("wl_3", "t3", 10000, 4000,
                       10000),  // U=0.40 -> fits neither
        };
        auto result = scheduler_->generate_schedule("node1", tasks);
        ASSERT_FALSE(IsSuccess(result));
        EXPECT_EQ(GetError(result).reason,
                  InfeasibleReason::UtilizationExceeded);
        EXPECT_EQ(GetError(result).cpu, -1);
    }

    // Case 2: Slot deadline conflict on every CPU (despite low utilization)
    {
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_1", "t1", 20000, 3000,
                       4000),  // U=0.15 -> CPU 3 [0,3ms)
            MakeTtTask("wl_2", "t2", 20000, 3000,
                       4000),  // U=0.15 -> CPU 2 [0,3ms)
            MakeTtTask("wl_3", "t3", 20000, 3000,
                       4000),  // U=0.15 -> fits neither
        };
        auto result = scheduler_->generate_schedule("node1", tasks);
        ASSERT_FALSE(IsSuccess(result));
        EXPECT_EQ(GetError(result).reason, InfeasibleReason::TtSlotConflict);
        EXPECT_EQ(GetError(result).cpu, -1);
    }

    // Case 3: Non-harmonic periods on every CPU
    {
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_1", "t1", 10000, 1000, 10000),  // CPU 3
            MakeTtTask("wl_2", "t2", 7000, 700, 7000),     // CPU 2
            MakeTtTask("wl_3", "t3", 11000, 1100,
                       11000),  // Non-harmonic with both
        };
        auto result = scheduler_->generate_schedule("node1", tasks);
        ASSERT_FALSE(IsSuccess(result));
        EXPECT_EQ(GetError(result).reason, InfeasibleReason::NonHarmonicPeriod);
        EXPECT_EQ(GetError(result).cpu, -1);
    }
}

TEST_F(GlobalSchedulerTest, TtPackingDeterministicAcrossRepeatedRuns)
{
    SetAvailableCpus("node1", {2, 3});
    // Fractional utilizations summing to exact bound (0.26 * 3 = 0.78)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_1", "t1", 30000, 7800, 30000),
        MakeTtTask("wl_2", "t2", 30000, 7800, 30000),
        MakeTtTask("wl_3", "t3", 30000, 7800, 30000),
    };

    auto first = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(first));
    const std::string baseline = GetTable(first).SerializeAsString();
    EXPECT_EQ(GetTable(first).partitions_size(), 1);

    for (int i = 0; i < 5; ++i) {
        auto run = scheduler_->generate_schedule("node1", tasks);
        ASSERT_TRUE(IsSuccess(run));
        EXPECT_EQ(GetTable(run).SerializeAsString(), baseline);
    }
}

// ─── 7. Capacity, Limits & Floating-Point Precision Edge Cases ──────────────

TEST_F(GlobalSchedulerTest, PreservesPinnedTtWorkloadCpuWhenAssigningNewWork)
{
    SetAvailableCpus("node1", {2, 3});
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("retained", "retained_task", 10000, 1000, 2000),
        MakeTtTask("new_work", "new_task", 5000, 1000, 2000),
    };
    // Pin retained to CPU 2 (not the highest-first default CPU 3) so the test
    // fails if the pinned-assignment step is bypassed.
    tasks[0].assigned_cpu = 2;

    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));
    const auto& table = GetTable(result);

    std::map<std::string, std::set<uint32_t>> cpus;
    for (const auto& partition : table.partitions()) {
        ASSERT_EQ(partition.cpuset().cpus_size(), 1);
        for (const auto& layer : partition.layers()) {
            for (const auto& slot : layer.tt_slots())
                cpus[slot.workload_id()].insert(partition.cpuset().cpus(0));
        }
    }
    EXPECT_EQ(cpus["retained"], (std::set<uint32_t>{2}));
    // Under highest-first packing, unpinned new_work selects CPU 3 first.
    EXPECT_EQ(cpus["new_work"], (std::set<uint32_t>{3}));
}

TEST_F(GlobalSchedulerTest, UnrolledSlotsExceedingNodeCapacityFails) {
    SetAvailableCpus("node1", {2, 3});
    // Non-harmonic periods on separate CPUs (1,000 us and 1,000,001 us)
    // produce LCM ≈ 1,000,001,000 us. Unrolled slots = 1,000,001 + 1000 > 2048.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_a", "task_fast", 1000, 100, 1000),
        MakeTtTask("wl_b", "task_coprime", 1000001, 100, 1000001),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::TtSlotCapacityExceeded);
}

TEST_F(GlobalSchedulerTest, TtSlotCapacityExactBoundary) {
    SetAvailableCpus("node1", {2, 3});
    // Case 1: Exactly 2048 slots (2047 + 1 = 2048) -> SUCCEEDS
    {
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_a", "t_fast", 1000, 10, 1000),
            MakeTtTask("wl_b", "t_slow", 2047000, 10, 2047000),
        };
        auto result = scheduler_->generate_schedule("node1", tasks);
        ASSERT_TRUE(IsSuccess(result));
        const auto& table = GetTable(result);
        int total_tt = 0;
        for (int p = 0; p < table.partitions_size(); ++p) {
            for (int l = 0; l < table.partitions(p).layers_size(); ++l) {
                total_tt += table.partitions(p).layers(l).tt_slots_size();
            }
        }
        EXPECT_EQ(total_tt, 2048);
    }

    // Case 2: Exactly 2049 slots (2048 + 1 = 2049 > 2048) -> FAILS with TtSlotCapacityExceeded
    {
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_a", "t_fast", 1000, 10, 1000),
            MakeTtTask("wl_b", "t_slow", 2048000, 10, 2048000),
        };
        auto result = scheduler_->generate_schedule("node1", tasks);
        ASSERT_FALSE(IsSuccess(result));
        EXPECT_EQ(GetError(result).reason, InfeasibleReason::TtSlotCapacityExceeded);
    }
}

TEST_F(GlobalSchedulerTest, HyperperiodExceedingUint32LimitFails) {
    SetAvailableCpus("node1", {2, 3});
    // Large periods (3,000,000,000 us and 4,000,000,000 us) produce LCM = 12×10^9 us > UINT32_MAX.
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_a", "task_3s", 3000000000u, 100, 3000000000u),
        MakeTtTask("wl_b", "task_4s", 4000000000u, 100, 4000000000u),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::TtSlotCapacityExceeded);
}

TEST_F(GlobalSchedulerTest, UtilizationHelperBoundaryPrecision) {
    // IEEE 754 double: 0.50 + 0.28 + 0.02 can exceed 0.80 by ~4.4e-17
    EXPECT_TRUE(GlobalScheduler::is_utilization_admissible(0.78, 0.0));
    EXPECT_TRUE(GlobalScheduler::is_utilization_admissible(0.50, 0.28));
    EXPECT_TRUE(GlobalScheduler::is_utilization_admissible(0.0, 0.78));
    EXPECT_FALSE(GlobalScheduler::is_utilization_admissible(0.7801, 0.0));
    EXPECT_FALSE(GlobalScheduler::is_utilization_admissible(0.50, 0.2801));
    EXPECT_FALSE(GlobalScheduler::is_utilization_admissible(1.0, 0.0));

    EXPECT_NEAR(GlobalScheduler::available_cbs_bandwidth(0.50, 0.0), 0.28, 1e-9);
    EXPECT_NEAR(GlobalScheduler::available_cbs_bandwidth(0.78, 0.0), 0.0, 1e-12);
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(0.85, 0.0), 0.0);
}

TEST_F(GlobalSchedulerTest, AvailableCbsBandwidthReturnsZeroEdgeCases)
{
    // 1. IEEE-754 negative drift inside (-U_EPSILON, 0]: std::max(0.0, avail)
    // -> exact 0.0
    //    (0.80 - 0.55 - 0.23 - 0.02 ≈ -1.04e-17 in IEEE-754 double)
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(0.55, 0.23), 0.0);
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(0.68, 0.10), 0.0);

    // 2. Slightly over bound within U_EPSILON (-U_EPSILON < avail < 0): clamped
    // to exact 0.0
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(0.78 + 5e-7, 0.0),
                     0.0);

    // 3. Past -U_EPSILON (avail <= -U_EPSILON): false branch returns exact 0.0
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(0.78 + 2e-6, 0.0),
                     0.0);
    EXPECT_DOUBLE_EQ(GlobalScheduler::available_cbs_bandwidth(1.0, 0.0), 0.0);

    // 4. End-to-end: TT within U_EPSILON tolerance leaves 0.0 CBS bandwidth
    SetAvailableCpus("node1", {2});
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt", "tt_edge", 2000000, 1560001,
                   2000000),  // U_tt = 0.7800005
        MakeCbsTask("wl_cbs", "cbs_tiny", 2500000, 1,
                    2500000),  // U_cbs = 0.0000004 (sum <= U_BOUND + U_EPSILON)
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::NoCbsBandwidth);
}

// ─── 8. End-to-End, Constants & Table Structure Verification ────────────────

TEST_F(GlobalSchedulerTest, Ddr007SampleWorkloads) {
    SetAvailableCpus("node1", {2, 3});
    // From DDR-007 §5.1:
    //   brake_ctrl    (L1, period=10ms,  wcet=2ms,   deadline=5ms)
    //   steer_ctrl    (L1, period=20ms,  wcet=2ms,   deadline=10ms)
    //   collision_det (L2, MIT=10ms,     wcet=1.5ms, deadline=10ms)
    //   lidar_proc    (L2, MIT=5ms,      wcet=2ms,   deadline=5ms)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("brake", "brake_ctrl", 10000, 2000, 5000),
        MakeTtTask("steer", "steer_ctrl", 20000, 2000, 10000),
        MakeCbsTask("collision", "col_detect", 10000, 1500, 10000),
        MakeCbsTask("lidar_proc", "lidar_main", 5000, 2000, 5000),
    };

    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.node_id(), "node1");
    EXPECT_GT(table.hyperperiod_us(), 0u);
    EXPECT_GT(table.partitions_size(), 0);

    int total_tt = 0;
    int total_cbs = 0;
    for (int p = 0; p < table.partitions_size(); ++p) {
        for (int l = 0; l < table.partitions(p).layers_size(); ++l) {
            total_tt += table.partitions(p).layers(l).tt_slots_size();
            total_cbs += table.partitions(p).layers(l).cbs_entries_size();
        }
        EXPECT_TRUE(table.partitions(p).cpuset().isolated());
    }

    EXPECT_EQ(total_tt, 3);
    EXPECT_GE(total_cbs, 2);
}

TEST_F(GlobalSchedulerTest, FeasibilityConstants) {
    EXPECT_DOUBLE_EQ(GlobalScheduler::U_OVERHEAD, 0.02);
    EXPECT_DOUBLE_EQ(GlobalScheduler::U_BOUND, 0.80);
    EXPECT_EQ(GlobalScheduler::CBS_MIN_EXEC_US, 100u);
    EXPECT_EQ(GlobalScheduler::MAX_NODE_TT_SLOTS, 2048u);
}

TEST_F(GlobalSchedulerTest, TableHasRequiredFields) {
    SetAvailableCpus("node1", {2});
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("brake", "brake_ctrl", 10000, 2000, 5000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_FALSE(table.table_id().empty());
    EXPECT_EQ(table.node_id(), "node1");
    EXPECT_GT(table.hyperperiod_us(), 0u);
    EXPECT_EQ(table.epoch_ns(), 0u);

    for (int p = 0; p < table.partitions_size(); ++p) {
        for (int l = 0; l < table.partitions(p).layers_size(); ++l) {
            const auto& layer = table.partitions(p).layers(l);
            for (int s = 0; s < layer.tt_slots_size(); ++s) {
                EXPECT_NE(layer.tt_slots(s).workload_id_hash(), 0u);
                EXPECT_NE(layer.tt_slots(s).task_id_hash(), 0u);
            }
        }
    }
}

TEST_F(GlobalSchedulerTest, MultiCpuMultipleTtSlotsWithCbsSucceeds)
{
    SetAvailableCpus("node1", {2, 3});
    // Reverse-sorted TT order: [CPU 3, CPU 2]
    // TT packing:
    //   wl_tt1 (U=0.20, P=10ms, D=5ms)   -> CPU 3 (U_tt=0.20)
    //   wl_tt2 (U=0.30, P=20ms, D=10ms)  -> CPU 3 (U_tt=0.50 <= 0.78,
    //   residual=0.28) wl_tt3 (U=0.35, P=20ms, D=20ms)  -> CPU 3 full (0.85 >
    //   0.78), spills to CPU 2 (U_tt=0.35, residual=0.43)
    // CBS Worst-Fit Decreasing:
    //   cbs_1 (U=0.30) -> CPU 2 (residual 0.43 > 0.28, new residual=0.13)
    //   cbs_2 (U=0.20) -> CPU 3 (residual 0.28 > 0.13, new residual=0.08)
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt1", "tt_1", 10000, 2000, 5000),
        MakeTtTask("wl_tt2", "tt_2", 20000, 6000, 10000),
        MakeTtTask("wl_tt3", "tt_3", 20000, 7000, 20000),
        MakeCbsTask("wl_cbs1", "cbs_1", 10000, 3000, 10000),
        MakeCbsTask("wl_cbs2", "cbs_2", 10000, 2000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_TRUE(IsSuccess(result));

    const auto& table = GetTable(result);
    EXPECT_EQ(table.hyperperiod_us(), 20000u);
    ASSERT_EQ(table.partitions_size(), 2);

    int total_tt = 0;
    int total_cbs = 0;
    for (int p = 0; p < table.partitions_size(); ++p) {
        for (int l = 0; l < table.partitions(p).layers_size(); ++l) {
            total_tt += table.partitions(p).layers(l).tt_slots_size();
            total_cbs += table.partitions(p).layers(l).cbs_entries_size();
        }
    }
    // tt_1 repeats 2x in 20ms, tt_2 1x, tt_3 1x -> 4 TT slots; 2 CBS entries
    EXPECT_EQ(total_tt, 4);
    EXPECT_EQ(total_cbs, 2);
}

TEST_F(GlobalSchedulerTest,
       MultiCpuMultipleTtSlotsWithCbsExceedingResidualFails)
{
    SetAvailableCpus("node1", {2, 3});
    // TT packing leaves 0.28 residual on both CPUs:
    //   wl_tt1 (U=0.20) + wl_tt2 (U=0.30) -> CPU 3 (U_tt=0.50, residual=0.28)
    //   wl_tt3 (U=0.50)                   -> CPU 2 (U_tt=0.50, residual=0.28)
    // CBS task needs U=0.30 -> exceeds 0.28 residual on both CPUs ->
    // UtilizationExceeded
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt1", "tt_1", 10000, 2000, 5000),
        MakeTtTask("wl_tt2", "tt_2", 20000, 6000, 10000),
        MakeTtTask("wl_tt3", "tt_3", 20000, 10000, 20000),
        MakeCbsTask("wl_cbs1", "cbs_over", 10000, 3000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
}

TEST_F(GlobalSchedulerTest,
       MultiCpuMultipleTtSlotsWithCbs2ExceedingResidualFailsOneSuccess)
{
    SetAvailableCpus("node1", {2, 3});
    // TT packing:
    //   wl_tt1 (U=0.20) + wl_tt2 (U=0.30) -> CPU 3 (U_tt=0.50, residual=0.28)
    //   wl_tt3 (U=0.70)                   -> CPU 2 (U_tt=0.70, residual=0.08)
    // CBS Worst-Fit Decreasing:
    //   cbs_fit  (U=0.20) -> fits CPU 3 (0.20 <= 0.28, new residual=0.08)
    //   cbs_fail (U=0.15) -> exceeds 0.08 residual on both CPUs -> rejects
    //   entire schedule
    std::vector<ClassifiedTask> tasks = {
        MakeTtTask("wl_tt1", "tt_1", 10000, 2000, 5000),
        MakeTtTask("wl_tt2", "tt_2", 20000, 6000, 10000),
        MakeTtTask("wl_tt3", "tt_3", 20000, 14000, 20000),
        MakeCbsTask("wl_cbs2", "cbs_fail", 10000, 1500, 10000),
        MakeCbsTask("wl_cbs1", "cbs_fit", 10000, 2000, 10000),
    };
    auto result = scheduler_->generate_schedule("node1", tasks);
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_EQ(GetError(result).task_id, "cbs_fail");
}

// ─── 008 P1: L2 per-CPU cap, shared-CPU bound, reject reason codes ──────────

namespace {

static_assert(GlobalScheduler::MAX_L2_PER_CPU == 16,
              "must equal PROMOTE_BUDGET in timpani-n/src/bpf/timpani.bpf.c");

// Small L2 tasks, so the per-CPU count and not utilization decides.
constexpr uint32_t kSmallL2PeriodUs = 100000;
constexpr uint32_t kSmallL2WcetUs = 100;

std::vector<ClassifiedTask> MakeSmallL2Tasks(size_t count)
{
    std::vector<ClassifiedTask> tasks;
    for (size_t i = 0; i < count; ++i) {
        ClassifiedTask t;
        t.workload_id = "wl_l2_" + std::to_string(i);
        t.task_id = "l2_" + std::to_string(i);
        t.mechanism = Mechanism::CBS;
        t.period_us = kSmallL2PeriodUs;
        t.wcet_us = kSmallL2WcetUs;
        t.deadline_us = kSmallL2PeriodUs;
        tasks.push_back(t);
    }
    return tasks;
}

std::map<uint32_t, int> CbsEntriesPerCpu(
    const timpani::node::v1::HierarchicalScheduleTable& table)
{
    std::map<uint32_t, int> per_cpu;
    for (const auto& part : table.partitions()) {
        for (const auto& layer : part.layers()) {
            for (uint32_t cpu : part.cpuset().cpus()) {
                per_cpu[cpu] += layer.cbs_entries_size();
            }
        }
    }
    return per_cpu;
}

}  // namespace

TEST_F(GlobalSchedulerTest, SixteenL2TasksOnOneCpuAreAccepted)
{
    // Arrange
    SetAvailableCpus("node1", {2});
    const auto tasks = MakeSmallL2Tasks(GlobalScheduler::MAX_L2_PER_CPU);

    // Act
    auto result = scheduler_->generate_schedule("node1", tasks);

    // Assert
    ASSERT_TRUE(IsSuccess(result));
    EXPECT_EQ(CbsEntriesPerCpu(GetTable(result))[2],
              static_cast<int>(GlobalScheduler::MAX_L2_PER_CPU));
}

TEST_F(GlobalSchedulerTest, SeventeenthL2TaskOnOneCpuIsRejectedAsNoCbsCpu)
{
    // Arrange
    SetAvailableCpus("node1", {2});
    const auto tasks = MakeSmallL2Tasks(GlobalScheduler::MAX_L2_PER_CPU + 1);

    // Act
    auto result = scheduler_->generate_schedule("node1", tasks);

    // Assert
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::NoCbsCpu);
    EXPECT_FALSE(GetError(result).task_id.empty());
    EXPECT_STREQ(infeasible_reason_code(GetError(result).reason), "NO_CPU");
}

TEST_F(GlobalSchedulerTest, ThirtyTwoL2TasksOnTwoCpusAreAccepted)
{
    // Arrange
    SetAvailableCpus("node1", {2, 3});
    const auto tasks = MakeSmallL2Tasks(2 * GlobalScheduler::MAX_L2_PER_CPU);

    // Act
    auto result = scheduler_->generate_schedule("node1", tasks);

    // Assert
    ASSERT_TRUE(IsSuccess(result));
    const auto per_cpu = CbsEntriesPerCpu(GetTable(result));
    EXPECT_EQ(per_cpu.at(2), static_cast<int>(GlobalScheduler::MAX_L2_PER_CPU));
    EXPECT_EQ(per_cpu.at(3), static_cast<int>(GlobalScheduler::MAX_L2_PER_CPU));
}

TEST_F(GlobalSchedulerTest, ThirtyThreeL2TasksOnTwoCpusAreRejectedAsNoCbsCpu)
{
    // Arrange
    SetAvailableCpus("node1", {2, 3});
    const auto tasks =
        MakeSmallL2Tasks(2 * GlobalScheduler::MAX_L2_PER_CPU + 1);

    // Act
    auto result = scheduler_->generate_schedule("node1", tasks);

    // Assert
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::NoCbsCpu);
}

// The reject threshold is U_BOUND minus U_OVERHEAD, not U_BOUND itself.
class SharedCpuBoundTest : public GlobalSchedulerTest
{
  protected:
    static constexpr uint32_t kTtPeriodUs = 20000;
    static constexpr uint32_t kTtWcetUs = 2000;
    static constexpr uint32_t kL2PeriodUs = 18000;

    // Largest L2 share that still fits next to the TT task.
    static double L2Room()
    {
        const double u_tt = static_cast<double>(kTtWcetUs) / kTtPeriodUs;
        return GlobalScheduler::U_BOUND - GlobalScheduler::U_OVERHEAD - u_tt;
    }

    ScheduleResult ScheduleWithL2Wcet(uint32_t l2_wcet_us)
    {
        SetAvailableCpus("node1", {2});
        std::vector<ClassifiedTask> tasks = {
            MakeTtTask("wl_tt", "tt_task", kTtPeriodUs, kTtWcetUs),
            MakeCbsTask("wl_cbs", "cbs_task", kL2PeriodUs, l2_wcet_us),
        };
        return scheduler_->generate_schedule("node1", tasks);
    }
};

TEST_F(SharedCpuBoundTest, TtPlusL2JustBelowEffectiveBoundIsAccepted)
{
    // Arrange
    const auto wcet =
        static_cast<uint32_t>(std::floor(L2Room() * kL2PeriodUs)) - 1;

    // Act
    auto result = ScheduleWithL2Wcet(wcet);

    // Assert
    EXPECT_TRUE(IsSuccess(result));
}

TEST_F(SharedCpuBoundTest, TtPlusL2AboveEffectiveBoundIsUtilExceeded)
{
    // Arrange: still below U_BOUND alone, so the overhead term decides.
    const auto wcet =
        static_cast<uint32_t>(std::ceil(L2Room() * kL2PeriodUs)) + 1;
    const double u_sum = static_cast<double>(kTtWcetUs) / kTtPeriodUs +
                         static_cast<double>(wcet) / kL2PeriodUs;
    ASSERT_LT(u_sum, GlobalScheduler::U_BOUND);

    // Act
    auto result = ScheduleWithL2Wcet(wcet);

    // Assert
    ASSERT_FALSE(IsSuccess(result));
    EXPECT_EQ(GetError(result).reason, InfeasibleReason::UtilizationExceeded);
    EXPECT_STREQ(infeasible_reason_code(GetError(result).reason),
                 "UTIL_EXCEEDED");
}

TEST(InfeasibleReasonCodeTest, MapsEveryReasonToItsLld008Code)
{
    // Arrange: one row per enumerator; a new enumerator needs a row here.
    const std::vector<std::pair<InfeasibleReason, std::string>> rows = {
        {InfeasibleReason::ParamInvalid, "PARAM_INVALID"},
        {InfeasibleReason::NonHarmonicPeriod, "NON_HARMONIC"},
        {InfeasibleReason::TtSlotConflict, "NO_CPU"},
        {InfeasibleReason::NoCbsBandwidth, "UTIL_EXCEEDED"},
        {InfeasibleReason::SafetyCbsExceeded, "UTIL_EXCEEDED"},
        {InfeasibleReason::NoCbsCpu, "NO_CPU"},
        {InfeasibleReason::UtilizationExceeded, "UTIL_EXCEEDED"},
        {InfeasibleReason::TtSlotCapacityExceeded, "NO_CPU"},
    };

    for (const auto& [reason, expected] : rows) {
        // Act
        const std::string code = infeasible_reason_code(reason);

        // Assert
        EXPECT_EQ(code, expected) << static_cast<int>(reason);
    }
}
