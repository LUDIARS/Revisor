// Domain: review-gate
// Port of src/leakage.mjs: secret detection in text and in the added lines of a diff.
// Findings carry the rule, the path and the line, never the matched value.
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

using lapilli::Json;

/** The content rules a line trips ("private-key", ..., "embedded-credential"). */
std::vector<std::string> leak_rules_for_line(std::string_view line);
/** redactSecretLines(text) for a string argument. */
std::string redact_secret_lines(std::string_view text);
/** scanTextForLeaks(text, path) -> { findings, totalFindings }. */
Json scan_text_for_leaks(std::string_view text, std::string_view path = "metadata");
/** scanAddedDiffForLeaks(unifiedDiff) -> { scannedAddedLines, findings, truncated, totalFindings }. */
Json scan_added_diff_for_leaks(std::string_view unified_diff);

} // namespace revisor::logic
