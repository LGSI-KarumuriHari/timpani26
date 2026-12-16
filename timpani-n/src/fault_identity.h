// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#ifndef TIMPANI_N_FAULT_IDENTITY_H
#define TIMPANI_N_FAULT_IDENTITY_H

#include <cstdint>
#include <string>

namespace timpani {
namespace node {

/**
 * @brief Sets the node and the time of a fault report where the caller left
 * them unset (empty node_id, timestamp_ns 0). A caller's own values win.
 *
 * A template over the FaultInfo accessors, so it builds in the host tests
 * without protobuf.
 */
template <class Fault>
void fill_fault_identity(Fault& fault, const std::string& node_id,
                         uint64_t now_ns)
{
    if (fault.node_id().empty()) fault.set_node_id(node_id);
    if (fault.timestamp_ns() == 0) fault.set_timestamp_ns(now_ns);
}

}  // namespace node
}  // namespace timpani

#endif  // TIMPANI_N_FAULT_IDENTITY_H
