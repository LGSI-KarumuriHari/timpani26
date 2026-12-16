// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

// Host tests for timpani-n/src/task_name_map.h: the task hash to task name
// map that gives a BPF fault report its task_id (feature 008 P1).

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>

#include "task_name_map.h"

namespace {

using timpani::node::TaskNameMap;

constexpr uint64_t HASH_A = 0x1234abcdULL;
constexpr uint64_t HASH_B = 0xfeedbeefULL;

}  // namespace

TEST(TaskNameMapTest, FindsTheNameOfAnInsertedHash)
{
    TaskNameMap names;

    names.set(HASH_A, "cbs_task");
    names.set(HASH_B, "tt_task");

    EXPECT_EQ(names.find(HASH_A), std::optional<std::string>("cbs_task"));
    EXPECT_EQ(names.find(HASH_B), std::optional<std::string>("tt_task"));
}

TEST(TaskNameMapTest, UnknownHashHasNoName)
{
    TaskNameMap names;
    names.set(HASH_A, "cbs_task");

    EXPECT_FALSE(names.find(HASH_B).has_value());
}

TEST(TaskNameMapTest, SameHashIsReplaced)
{
    TaskNameMap names;

    names.set(HASH_A, "old_name");
    names.set(HASH_A, "new_name");

    EXPECT_EQ(names.find(HASH_A), std::optional<std::string>("new_name"));
}

TEST(TaskNameMapTest, ClearForgetsEveryName)
{
    TaskNameMap names;
    names.set(HASH_A, "cbs_task");
    names.set(HASH_B, "tt_task");

    names.clear();

    EXPECT_FALSE(names.find(HASH_A).has_value());
    EXPECT_FALSE(names.find(HASH_B).has_value());
}

TEST(TaskNameMapTest, EmptyNameIsNotStored)
{
    TaskNameMap names;
    names.set(HASH_A, "cbs_task");

    names.set(HASH_A, "");

    // An empty name would be sent as a task_id that names nothing.
    EXPECT_EQ(names.find(HASH_A), std::optional<std::string>("cbs_task"));
}
