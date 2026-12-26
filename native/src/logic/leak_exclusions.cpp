// Domain: review-gate
#include "logic/leak_exclusions.hpp"

#include "common/js_regex.hpp"
#include "logic/host_identifiers.hpp"

#include <algorithm>

#include <string>

namespace revisor::logic {
namespace {

std::string normalize_repo_path(std::string_view path) {
    std::string out(path);
    for (char& c : out)
        if (c == '\\') c = '/';
    return out;
}

} // namespace

bool is_generated_report_path(std::string_view path) {
    static const js::JsRegex generated(R"((^|\/)report\/|\.html?$|\.html\.json$)", "i");
    return generated.test(normalize_repo_path(path));
}

bool is_test_path(std::string_view path) {
    static const js::JsRegex test_dir(R"((^|\/)(tests?|__tests__|fixtures?)\/)", "i");
    static const js::JsRegex test_file(R"(\.(test|spec)\.[a-z0-9]+$)", "i");
    const std::string normalized = normalize_repo_path(path);
    return test_dir.test(normalized) || test_file.test(normalized);
}

bool is_excluded_host_finding(const lapilli::Json& finding, const std::vector<std::string>& roots) {
    if (!finding.is_object() || !finding.contains("kind") || !finding["kind"].is_string()) return false;
    const std::string kind = finding["kind"].get<std::string>();
    if (std::find(kHostFindingKinds.begin(), kHostFindingKinds.end(), kind) == kHostFindingKinds.end()) return false;
    const std::string path = finding.contains("path") && finding["path"].is_string() ? finding["path"].get<std::string>() : "";
    if (is_generated_report_path(path) || is_test_path(path)) return true;
    if (kind != "local-path") return false;
    // `finding.lineText ?? ""`: a string is scanned, anything else matches nothing.
    if (finding.contains("lineText") && !finding["lineText"].is_null() && !finding["lineText"].is_string()) return false;
    const std::string line = finding.contains("lineText") && finding["lineText"].is_string() ? finding["lineText"].get<std::string>() : "";
    return local_paths_all_under_roots(line, roots);
}

} // namespace revisor::logic
