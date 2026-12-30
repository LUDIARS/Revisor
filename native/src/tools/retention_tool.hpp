// Domain: persistent-review-state
// `revisor-native state-retention <report|apply|vacuum> --db <revisor.db> [options]`: the
// operator's tool of src/retention/state-retention-tool.mjs (scripts/state-retention.mjs).
// Nothing in Revisor runs it by itself. It prints counts and sizes only.
#pragma once

#include <string>
#include <vector>

namespace revisor::tools {

int run_retention_tool(const std::vector<std::string>& args);

} // namespace revisor::tools
