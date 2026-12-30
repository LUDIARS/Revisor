// Domain: review-gate
// Unified-diff pieces the diff scanners share (leakage.mjs and confidential-terms.mjs carry
// identical copies of these helpers).
#pragma once

#include "common/js_regex.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace revisor::logic {

/** /^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@/ */
const js::JsRegex& hunk_header();

/** diffPath: the path of a `+++ ` header (null for /dev/null or an undecodable quoted path). */
std::optional<std::string> diff_path(std::string_view raw);

} // namespace revisor::logic
