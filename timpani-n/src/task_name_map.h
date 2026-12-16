// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#ifndef TIMPANI_N_TASK_NAME_MAP_H
#define TIMPANI_N_TASK_NAME_MAP_H

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

namespace timpani {
namespace node {

/**
 * @brief Task hash to task name (TtSlot / CbsConfig task_id) of the
 * applied table.
 *
 * A BPF fault event carries only hashes; this map gives its report the
 * task_id. Not thread-safe: main.cpp guards it with the mutex of its other
 * workload maps.
 */
class TaskNameMap
{
  public:
    /// Stores @p name for @p task_id_hash. An empty name is ignored, so a
    /// report never carries a task_id that names nothing.
    void set(uint64_t task_id_hash, const std::string& name)
    {
        if (name.empty()) return;
        names_[task_id_hash] = name;
    }

    /// The name of @p task_id_hash, or none if the hash is not known.
    std::optional<std::string> find(uint64_t task_id_hash) const
    {
        const auto it = names_.find(task_id_hash);
        if (it == names_.end()) return std::nullopt;
        return it->second;
    }

    void clear() { names_.clear(); }

  private:
    std::unordered_map<uint64_t, std::string> names_;
};

}  // namespace node
}  // namespace timpani

#endif  // TIMPANI_N_TASK_NAME_MAP_H
