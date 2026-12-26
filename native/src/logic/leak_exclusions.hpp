// Domain: review-gate
// Port of the path rules of src/leak-exclusions.mjs (generated reports and tests are not counted
// for the kinded host findings) and isExcludedHostFinding.
#pragma once

#include <lapilli/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

bool is_generated_report_path(std::string_view path);
bool is_test_path(std::string_view path);

inline const std::vector<std::string> kHostFindingKinds = {"private-ip", "local-path", "machine-name", "site-name"};

/** isExcludedHostFinding(finding, { workspaceRoots }); `roots` are normalizeWorkspaceRoots results. */
bool is_excluded_host_finding(const lapilli::Json& finding, const std::vector<std::string>& roots);

} // namespace revisor::logic
