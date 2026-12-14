// Port of the path rules of src/leak-exclusions.mjs (generated reports and tests are not counted
// for the kinded host findings). isExcludedHostFinding follows with host-identifiers.
#pragma once

#include <string_view>

namespace revisor::logic {

bool is_generated_report_path(std::string_view path);
bool is_test_path(std::string_view path);

} // namespace revisor::logic
