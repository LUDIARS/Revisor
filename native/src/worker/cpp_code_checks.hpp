// Domain: review-gate
// The two C++ rows: the code checks (src/cpp-code-check-ci.mjs, src/cpp-code-checks/*) and the
// dependencies (src/native-deps-ci.mjs), which Node still computes in a child process.
#pragma once

#include "lapilli/json.hpp"
#include "worker/check_options.hpp"

#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** parseWrittenLines(diffText): { file: [[start, end], ...] } in first-seen order. */
Json parse_written_lines(const std::string& diff_text);
bool is_cpp_source(const std::string& path);
/** changedSourcePaths(root, base) of src/praesidium/files.mjs. Throws on a git failure. */
std::vector<std::string> changed_source_paths(const std::string& root, const std::string& base);
/** runNativeDependencyCheck(options) through the Node bridge: the row, or null. */
Json run_native_dependency_check(const CheckOptions& options);
/** runCppCodeChecks(options): the row, or null. */
Json run_cpp_code_checks(const CheckOptions& options);

} // namespace revisor::worker
