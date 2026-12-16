// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

// Host tests for timpani-n/src/fault_identity.h: the node and time that
// NodeClient::send_fault puts into a FaultInfo (feature 008 P1).

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "fault_identity.h"

namespace {

using timpani::node::fill_fault_identity;

constexpr uint64_t NOW_NS = 1700000000123456789ULL;
constexpr uint64_t CALLER_NS = 42ULL;

// The four FaultInfo accessors send_fault uses, without protobuf.
struct FakeFault {
    std::string node;
    uint64_t time_ns = 0;
    const std::string& node_id() const { return node; }
    void set_node_id(const std::string& v) { node = v; }
    uint64_t timestamp_ns() const { return time_ns; }
    void set_timestamp_ns(uint64_t v) { time_ns = v; }
};

}  // namespace

TEST(FaultIdentityTest, EmptyNodeAndZeroTimeAreFilled)
{
    FakeFault fault;

    fill_fault_identity(fault, "node01", NOW_NS);

    EXPECT_EQ(fault.node_id(), "node01");
    EXPECT_EQ(fault.timestamp_ns(), NOW_NS);
}

TEST(FaultIdentityTest, CallerValuesAreKept)
{
    FakeFault fault;
    fault.node = "caller_node";
    fault.time_ns = CALLER_NS;

    fill_fault_identity(fault, "node01", NOW_NS);

    EXPECT_EQ(fault.node_id(), "caller_node");
    EXPECT_EQ(fault.timestamp_ns(), CALLER_NS);
}
