// Domain: review-gate
// Port of src/host-identifiers.mjs: the built-in detectors for LAN / Tailscale addresses and
// full PC paths, and the validation of the dictionary's categories and workspace roots.
// The detectors answer only whether a line matched; they never hand the value back.
#pragma once

#include <lapilli/json.hpp>

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

inline const std::vector<std::string> kBuiltinDetectorKinds = {"private-ip", "local-path"};
inline const std::vector<std::string> kKeywordCategoryKinds = {"machine-name", "site-name"};
inline const std::vector<std::string> kCategoryModes = {"advisory", "enforce", "off"};
inline const std::string kDefaultCategoryMode = "advisory";

bool contains_private_ip(std::string_view line);
bool contains_local_path(std::string_view line);
bool contains_builtin(std::string_view kind, std::string_view line);

/** normalizeCategoryModes; throws js::ThrownError("Error", …) on a malformed declaration. */
lapilli::Json normalize_category_modes(const lapilli::Json& raw, bool undefined);
/** normalizeWorkspaceRoots; throws js::ThrownError("Error", …). */
std::vector<std::string> normalize_workspace_roots(const lapilli::Json& raw, bool undefined);

bool local_paths_all_under_roots(std::string_view line, const std::vector<std::string>& roots);

/** The kinds enabledBuiltinDetectors returns, in order. */
std::vector<std::string> enabled_builtin_detector_kinds(const lapilli::Json& category_modes);

} // namespace revisor::logic
