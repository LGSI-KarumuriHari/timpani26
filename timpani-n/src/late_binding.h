// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#ifndef TIMPANI_N_LATE_BINDING_H
#define TIMPANI_N_LATE_BINDING_H

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace timpani {
namespace node {

/**
 * @brief Task names the last full-table apply could not find (feature 008
 * P1, late binding).
 *
 * The table may arrive before the application threads exist. main.cpp keeps
 * the names here and applies the stored table again once one of them shows
 * up. Not thread-safe: main.cpp guards it with its late binding mutex.
 */
class UnresolvedTaskNames
{
  public:
    /// Answers whether a process or thread with that name exists now.
    using ExistsFn = std::function<bool(const std::string&)>;

    /// The names left by a new apply; they replace the old ones.
    void replace(std::set<std::string> names) { names_ = std::move(names); }

    void clear() { names_.clear(); }

    bool empty() const { return names_.empty(); }

    const std::set<std::string>& names() const { return names_; }

    /// The recorded names that @p exists finds now. An empty set does no
    /// lookup, so the scan costs nothing once every task is bound.
    std::set<std::string> found_now(const ExistsFn& exists) const
    {
        std::set<std::string> found;
        for (const auto& name : names_) {
            if (exists(name)) found.insert(name);
        }
        return found;
    }

  private:
    std::set<std::string> names_;
};

/**
 * @brief The stored table and its unresolved names, with the two decisions
 * of late binding: apply the table again only when a recorded name exists
 * now, and forget everything on STOP.
 *
 * Templated on the table type, so no proto header is needed. Not
 * thread-safe: main.cpp guards it with its late binding mutex.
 */
template <typename Table>
class LateBinding
{
  public:
    using ExistsFn = UnresolvedTaskNames::ExistsFn;
    /// Applies the table again; gives the names still unresolved.
    using ReapplyFn = std::function<std::set<std::string>(
        const Table& table, const std::set<std::string>& found)>;

    /// A new table: it and its unresolved names replace the old ones.
    void on_table(const Table& table, std::set<std::string> unresolved)
    {
        table_ = table;
        names_.replace(std::move(unresolved));
    }

    /// STOP: applying the stored table again would bring the stopped
    /// workload back.
    void on_stop()
    {
        table_.reset();
        names_.clear();
    }

    /// One scan: calls @p reapply with the stored table only when a
    /// recorded name exists now. Gives the names found (empty: no apply).
    std::set<std::string> scan(const ExistsFn& exists, const ReapplyFn& reapply)
    {
        if (!table_) return {};
        std::set<std::string> found = names_.found_now(exists);
        if (found.empty()) return found;
        names_.replace(reapply(*table_, found));
        return found;
    }

    const std::set<std::string>& names() const { return names_.names(); }

  private:
    std::optional<Table> table_;
    UnresolvedTaskNames names_;
};

/// "a,b" for the log; "-" when there is no name, so the field is never
/// empty for the tools that read the log.
inline std::string format_task_names(const std::set<std::string>& names)
{
    if (names.empty()) return "-";
    std::string text;
    for (const auto& name : names) {
        if (!text.empty()) text += ",";
        text += name;
    }
    return text;
}

}  // namespace node
}  // namespace timpani

#endif  // TIMPANI_N_LATE_BINDING_H
