// Domain: review-gate
// Port of src/change-classification.mjs: one place that decides what kind of change a PR is.
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

using lapilli::Json;

/** CHANGE_KINDS, in the order classifyChange lists them. */
const std::vector<std::string>& change_kinds();

/** classifyPath(path): code / docs / test / config / infra / asset / generated. */
std::string classify_path(std::string_view path);

struct DiffLineStats {
    long long added = 0;
    long long removed = 0;
    [[nodiscard]] long long changed_lines() const noexcept { return added + removed; }
};
DiffLineStats diff_line_stats(std::string_view unified_diff);

bool is_docs_only_change(const std::vector<std::string>& changed_paths);
bool is_docs_or_config_only_change(const std::vector<std::string>& changed_paths);
bool is_dependency_only_change(const std::vector<std::string>& changed_paths, const std::vector<std::string>& gitlink_paths = {});

/** classifyChange({ changedPaths, unifiedDiff, gitlinkPaths }) as the Node object. */
Json classify_change(const std::vector<std::string>& changed_paths, std::string_view unified_diff,
                     const std::vector<std::string>& gitlink_paths);

} // namespace revisor::logic
