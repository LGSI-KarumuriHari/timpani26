// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

// Host tests for timpani-n/src/late_binding.h: the task names the last
// full-table apply could not find, and which of them exist now (feature 008
// P1, late binding).

#include <gtest/gtest.h>

#include <functional>
#include <set>
#include <string>

#include "late_binding.h"

namespace {

using timpani::node::format_task_names;
using timpani::node::LateBinding;
using timpani::node::UnresolvedTaskNames;

using Names = std::set<std::string>;

// A lookup that reports the names of @p alive as existing and counts calls.
struct FakeLookup {
    Names alive;
    int calls = 0;

    bool operator()(const std::string& name)
    {
        ++calls;
        return alive.count(name) > 0;
    }
};

// A re-apply that records the table and names it got and returns @p left as
// the names still unresolved.
struct FakeReapply {
    Names left;
    int calls = 0;
    int table = 0;
    Names found{};

    Names operator()(const int& applied, const Names& found_now)
    {
        ++calls;
        table = applied;
        found = found_now;
        return left;
    }
};

}  // namespace

TEST(LateBindingTest, RecordsTheNamesOfAnApply)
{
    UnresolvedTaskNames unresolved;

    unresolved.replace({"cbs_a", "tt_b"});

    EXPECT_FALSE(unresolved.empty());
    EXPECT_EQ(unresolved.names(), (Names{"cbs_a", "tt_b"}));
}

TEST(LateBindingTest, NoneFoundGivesAnEmptyResult)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a", "tt_b"});
    FakeLookup lookup;

    const Names found = unresolved.found_now(std::ref(lookup));

    EXPECT_TRUE(found.empty());
    EXPECT_EQ(lookup.calls, 2);
    EXPECT_EQ(unresolved.names(), (Names{"cbs_a", "tt_b"}));
}

TEST(LateBindingTest, OneOfTwoFound)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a", "tt_b"});
    FakeLookup lookup{{"tt_b"}};

    const Names found = unresolved.found_now(std::ref(lookup));

    EXPECT_EQ(found, (Names{"tt_b"}));
}

TEST(LateBindingTest, AllFound)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a", "tt_b"});
    FakeLookup lookup{{"cbs_a", "tt_b", "other"}};

    const Names found = unresolved.found_now(std::ref(lookup));

    EXPECT_EQ(found, (Names{"cbs_a", "tt_b"}));
}

TEST(LateBindingTest, NewApplyReplacesTheSet)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a", "tt_b"});

    unresolved.replace({"cbs_c"});

    EXPECT_EQ(unresolved.names(), (Names{"cbs_c"}));
}

TEST(LateBindingTest, ApplyWithoutMissingNamesEmptiesTheSet)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a"});

    unresolved.replace({});

    EXPECT_TRUE(unresolved.empty());
}

TEST(LateBindingTest, EmptySetDoesNoLookup)
{
    UnresolvedTaskNames unresolved;
    FakeLookup lookup{{"cbs_a"}};

    const Names found = unresolved.found_now(std::ref(lookup));

    EXPECT_TRUE(found.empty());
    EXPECT_EQ(lookup.calls, 0);
}

TEST(LateBindingTest, ClearEmptiesTheSet)
{
    UnresolvedTaskNames unresolved;
    unresolved.replace({"cbs_a"});

    unresolved.clear();

    EXPECT_TRUE(unresolved.empty());
}

TEST(LateBindingTest, FormatsNamesForTheLog)
{
    EXPECT_EQ(format_task_names({"cbs_a", "tt_b"}), "cbs_a,tt_b");
    EXPECT_EQ(format_task_names({"cbs_a"}), "cbs_a");
    EXPECT_EQ(format_task_names({}), "-");
}

TEST(LateBindingTest, ScanWithoutTableDoesNothing)
{
    LateBinding<int> late;
    FakeLookup lookup{{"cbs_a"}};
    FakeReapply reapply;

    const Names found = late.scan(std::ref(lookup), std::ref(reapply));

    EXPECT_TRUE(found.empty());
    EXPECT_EQ(lookup.calls, 0);
    EXPECT_EQ(reapply.calls, 0);
}

TEST(LateBindingTest, NeverAppearingNameNeverReapplies)
{
    LateBinding<int> late;
    late.on_table(7, {"cbs_a"});
    FakeLookup lookup;
    FakeReapply reapply;

    for (int second = 0; second < 10; ++second) {
        EXPECT_TRUE(late.scan(std::ref(lookup), std::ref(reapply)).empty());
    }

    EXPECT_EQ(lookup.calls, 10);
    EXPECT_EQ(reapply.calls, 0);
    EXPECT_EQ(late.names(), (Names{"cbs_a"}));
}

TEST(LateBindingTest, FoundNameReappliesTheStoredTableOnce)
{
    LateBinding<int> late;
    late.on_table(7, {"cbs_a", "tt_b"});
    FakeLookup lookup{{"cbs_a"}};
    FakeReapply reapply{{"tt_b"}};

    const Names found = late.scan(std::ref(lookup), std::ref(reapply));
    lookup.alive.clear();
    late.scan(std::ref(lookup), std::ref(reapply));

    EXPECT_EQ(found, (Names{"cbs_a"}));
    EXPECT_EQ(reapply.calls, 1);
    EXPECT_EQ(reapply.table, 7);
    EXPECT_EQ(reapply.found, (Names{"cbs_a"}));
    EXPECT_EQ(late.names(), (Names{"tt_b"}));
}

TEST(LateBindingTest, NothingLeftAfterReapplyEndsTheLookups)
{
    LateBinding<int> late;
    late.on_table(7, {"cbs_a"});
    FakeLookup lookup{{"cbs_a"}};
    FakeReapply reapply;
    late.scan(std::ref(lookup), std::ref(reapply));
    lookup.calls = 0;

    late.scan(std::ref(lookup), std::ref(reapply));

    EXPECT_EQ(lookup.calls, 0);
    EXPECT_EQ(reapply.calls, 1);
}

TEST(LateBindingTest, NewTableReplacesTableAndNames)
{
    LateBinding<int> late;
    late.on_table(1, {"cbs_a"});
    late.on_table(2, {"tt_b"});
    FakeLookup lookup{{"cbs_a", "tt_b"}};
    FakeReapply reapply;

    const Names found = late.scan(std::ref(lookup), std::ref(reapply));

    EXPECT_EQ(found, (Names{"tt_b"}));
    EXPECT_EQ(reapply.table, 2);
}

TEST(LateBindingTest, StopEndsLateBinding)
{
    LateBinding<int> late;
    late.on_table(7, {"cbs_a"});
    FakeLookup lookup{{"cbs_a"}};
    FakeReapply reapply;

    late.on_stop();
    const Names found = late.scan(std::ref(lookup), std::ref(reapply));

    EXPECT_TRUE(found.empty());
    EXPECT_TRUE(late.names().empty());
    EXPECT_EQ(lookup.calls, 0);
    EXPECT_EQ(reapply.calls, 0);
}
