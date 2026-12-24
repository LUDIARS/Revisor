// Domain: review-gate
#include "logic/confidential_terms.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/host_identifiers.hpp"
#include "logic/leak_exclusions.hpp"
#include "logic/unified_diff.hpp"

#include <lapilli/text.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace revisor::logic {
namespace {

using lapilli::Json;

constexpr std::size_t kMaxFindings = 100;
constexpr std::uintmax_t kMaxTermsFileBytes = 1024 * 1024;
const std::vector<std::string> kTermMatchModes = {"substring", "word", "token"};

[[noreturn]] void fail(const std::string& message) { throw js::ThrownError("Error", message); }

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// /^[A-Za-z0-9][A-Za-z0-9._:-]{0,63}$/
bool is_safe_term_id(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    const auto alnum = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!alnum(id[0])) return false;
    for (std::size_t k = 1; k < id.size(); ++k) {
        const char c = id[k];
        if (!alnum(c) && c != '.' && c != '_' && c != ':' && c != '-') return false;
    }
    return true;
}

// The code point that ends just before byte `at`, or nullopt at the start.
std::optional<char32_t> code_point_before(std::string_view text, std::size_t at) {
    if (at == 0) return std::nullopt;
    std::size_t start = at - 1;
    while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80 && at - start < 4) --start;
    const auto cps = js::code_points(text.substr(start, at - start));
    return cps.empty() ? std::nullopt : std::optional<char32_t>(cps.back());
}

std::optional<char32_t> code_point_at(std::string_view text, std::size_t at) {
    if (at >= text.size()) return std::nullopt;
    std::size_t end = at + 1;
    while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80 && end - at < 4) ++end;
    const auto cps = js::code_points(text.substr(at, end - at));
    return cps.empty() ? std::nullopt : std::optional<char32_t>(cps.front());
}

// `(?<!B)value(?!B)` with the u flag, B = [\p{L}\p{N}] (word) or [\p{L}\p{N}_] (token).
bool bounded_match(std::string_view haystack, std::string_view value, bool token) {
    const auto is_boundary_char = [&](std::optional<char32_t> cp) {
        return cp && (js::is_letter_or_number(*cp) || (token && *cp == U'_'));
    };
    for (std::size_t at = haystack.find(value); at != std::string_view::npos; at = haystack.find(value, at + 1)) {
        // UTF-8 is self-synchronising: a match of valid text starts on a code point.
        if (at < haystack.size() && (static_cast<unsigned char>(haystack[at]) & 0xC0) == 0x80) continue;
        if (is_boundary_char(code_point_before(haystack, at))) continue;
        if (is_boundary_char(code_point_at(haystack, at + value.size()))) continue;
        return true;
    }
    return false;
}

// confidentialTermMatches with the lower-cased text computed once for every term of a line.
bool term_matches_prepared(std::string_view text, const std::string& lowered, const ConfidentialTerm& term) {
    const std::string_view haystack = term.case_sensitive ? text : std::string_view(lowered);
    if (term.match != "word" && term.match != "token") return haystack.find(term.value) != std::string_view::npos;
    return bounded_match(haystack, term.value, term.match == "token");
}

std::string lower_trimmed(const Json& value) {
    return value.is_string() ? js::to_lower_case(js::trim(value.get<std::string>())) : std::string();
}

bool is_absolute_local(std::string_view path) {
#ifdef _WIN32
    if (!path.empty() && (path[0] == '/' || path[0] == '\\')) return true;
    return path.size() >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
           path[1] == ':' && (path[2] == '/' || path[2] == '\\');
#else
    return !path.empty() && path[0] == '/';
#endif
}

Json read_terms_file(const std::string& path) {
    if (!is_absolute_local(path) || lapilli::text::starts_with(path, "\\\\") || lapilli::text::starts_with(path, "//"))
        fail("The confidential terms file must use an absolute local path.");
    std::string contents;
    try {
        namespace fs = std::filesystem;
        const std::u8string u8(path.begin(), path.end());
        const fs::path file(u8);
        if (fs::file_size(file) > kMaxTermsFileBytes) throw std::runtime_error("too-large");
        if (fs::is_directory(file)) throw std::runtime_error("directory");
        std::ifstream in(file, std::ios::binary);
        if (!in) throw std::runtime_error("open");
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (in.bad()) throw std::runtime_error("read");
        contents = js::decode_utf8_lossy(buffer.str());
    } catch (...) {
        // The path is local configuration and must not be copied into persisted advisories.
        fail("Cannot read the confidential terms file.");
    }
    // JSON.parse does not skip a byte order mark.
    std::optional<Json> parsed;
    if (!lapilli::text::starts_with(contents, "\xEF\xBB\xBF")) parsed = lapilli::json::try_parse(contents);
    if (!parsed) fail("The confidential terms file is not valid JSON.");
    return std::move(*parsed);
}

void normalize_enforcement(const Json& raw, ConfidentialPolicy& policy) {
    if (!raw.contains("enforcement")) return;
    const Json& enforcement = raw["enforcement"];
    if (!enforcement.is_object() || !enforcement.contains("mode") || enforcement["mode"] != "enforce-except" ||
        !enforcement.contains("exceptRepositories") || !enforcement["exceptRepositories"].is_array())
        fail("Confidential term enforcement must declare mode enforce-except and exceptRepositories.");
    static const js::JsRegex repository_pattern(R"(^[a-z0-9._-]+\/(?:\*|[a-z0-9._-]+)$)");
    std::vector<std::string> except;
    for (const Json& value : enforcement["exceptRepositories"]) except.push_back(lower_trimmed(value));
    for (const auto& pattern : except)
        if (!repository_pattern.test(pattern)) fail("Confidential term enforcement lists an invalid repository pattern.");
    policy.enforcement_mode = "enforce-except";
    policy.except_repositories = std::move(except);
}

bool is_excepted_repository(const ConfidentialPolicy* policy, const Json& repository) {
    const std::string name = lower_trimmed(repository);
    if (name.empty() || !policy) return false;
    return std::any_of(policy->except_repositories.begin(), policy->except_repositories.end(), [&](const std::string& pattern) {
        if (pattern.size() >= 2 && pattern.compare(pattern.size() - 2, 2, "/*") == 0)
            return name.rfind(pattern.substr(0, pattern.size() - 1), 0) == 0;
        return name == pattern;
    });
}

struct ActiveMatchers {
    std::vector<ConfidentialTerm> terms;
    std::vector<HostDetector> detectors;
    std::vector<std::string> workspace_roots;
};

ActiveMatchers active_matchers(const ConfidentialPolicy& policy) {
    ActiveMatchers active;
    for (const auto& term : policy.terms) {
        const bool off = term.category && !term.category->empty() && policy.categories.is_object() &&
                         policy.categories.contains(*term.category) && policy.categories[*term.category] == "off";
        if (!off) active.terms.push_back(term);
    }
    for (const auto& kind : enabled_builtin_detector_kinds(policy.categories)) active.detectors.push_back({kind, kind});
    active.workspace_roots = policy.workspace_roots;
    return active;
}

bool host_finding_excluded(const std::optional<std::vector<std::string>>& exclusions, const std::optional<std::string>& kind,
                           const std::string& path, const std::string& line_text) {
    if (!exclusions || !kind) return false;
    return is_excluded_host_finding(Json{{"kind", *kind}, {"path", path}, {"lineText", line_text}}, *exclusions);
}

Json finding_json(const std::string& term_id, const std::string& path, double line, const std::optional<std::string>& kind) {
    Json finding = Json::object();
    finding["termId"] = term_id;
    finding["path"] = path;
    finding["line"] = js::number(line);
    if (kind && !kind->empty()) finding["kind"] = *kind;
    return finding;
}

std::optional<std::string> kind_of(const Json& finding) {
    if (finding.contains("kind") && finding["kind"].is_string() && !finding["kind"].get<std::string>().empty())
        return finding["kind"].get<std::string>();
    return std::nullopt;
}

std::string kind_breakdown(const Json& findings) {
    std::vector<std::pair<std::string, std::size_t>> counts;  // insertion order, as a Map
    std::size_t total = 0;
    for (const Json& finding : findings) {
        ++total;
        const auto kind = kind_of(finding);
        if (!kind) continue;
        auto it = std::find_if(counts.begin(), counts.end(), [&](const auto& entry) { return entry.first == *kind; });
        if (it == counts.end()) counts.emplace_back(*kind, 1);
        else ++it->second;
    }
    if (counts.empty()) return "";
    std::size_t categorized = 0;
    for (const auto& [kind, count] : counts) categorized += count;
    // The kinds are the fixed ASCII vocabulary, where localeCompare orders as plain comparison.
    std::stable_sort(counts.begin(), counts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> parts;
    if (total > categorized) parts.push_back("語 " + std::to_string(total - categorized));
    for (const auto& [kind, count] : counts) parts.push_back(kind + " " + std::to_string(count));
    std::string joined;
    for (std::size_t k = 0; k < parts.size(); ++k) joined += (k ? ", " : "") + parts[k];
    return " [種類: " + joined + "]";
}

std::string number_text(const Json& value) {
    if (value.is_number_integer()) return std::to_string(value.get<std::int64_t>());
    if (value.is_number_unsigned()) return std::to_string(value.get<std::uint64_t>());
    return lapilli::json::stringify(value);
}

struct FindingGroup {
    Json findings = Json::array();
    std::size_t total = 0;
    std::set<std::string> labels;
};

void add_to_group(FindingGroup& group, const Json& finding) {
    if (group.findings.size() < kMaxFindings) group.findings.push_back(finding);
    group.total += 1;
    group.labels.insert(finding["path"].get<std::string>());
}

std::optional<std::string> summarize_group(const FindingGroup& group) {
    Json result = Json::object();
    result["scanned"] = true;
    result["findings"] = group.findings;
    result["totalFindings"] = group.total;
    result["totalFiles"] = group.labels.size();
    return confidential_terms_advisory(result);
}

Json pull_request_text_findings(const Json& title, const Json& body, const ActiveMatchers& active) {
    const std::optional<std::vector<std::string>> exclusions = active.workspace_roots;
    Json all = scan_text_for_confidential_terms(title, active.terms, "[pr-title]", active.detectors, exclusions);
    for (Json& finding : scan_text_for_confidential_terms(body, active.terms, "[pr-body]", active.detectors, exclusions))
        all.push_back(std::move(finding));
    return all;
}

} // namespace

bool confidential_term_matches(std::string_view text, const ConfidentialTerm& term) {
    return term_matches_prepared(text, term.case_sensitive ? std::string() : js::to_lower_case(text), term);
}

std::vector<ConfidentialTerm> normalize_confidential_terms(const Json& raw) {
    if (!raw.is_object() || !raw.contains("keywords") || !raw["keywords"].is_array())
        fail("Confidential terms file must be an object with a keywords array.");
    struct Entry {
        std::optional<std::string> candidate_id;
        std::string value;
        std::optional<std::string> category;
        std::optional<std::string> match;
        bool case_sensitive = false;
    };
    std::vector<Entry> entries;
    for (const Json& entry : raw["keywords"]) {
        const bool is_string = entry.is_string();
        const bool is_object = entry.is_object();
        const Json* value = is_string ? &entry : (is_object && entry.contains("value") ? &entry["value"] : nullptr);
        if (!value || !value->is_string() || js::trim(value->get<std::string>()).empty()) continue;
        const Json* category = is_object && entry.contains("category") ? &entry["category"] : nullptr;
        if (category && !(category->is_string() && contains(kKeywordCategoryKinds, category->get<std::string>())))
            fail("A confidential keyword declares an unknown category.");
        const Json* match = is_object && entry.contains("match") ? &entry["match"] : nullptr;
        if (match && !(match->is_string() && contains(kTermMatchModes, match->get<std::string>())))
            fail("A confidential keyword declares an unknown match mode.");
        const Json* case_sensitive = is_object && entry.contains("caseSensitive") ? &entry["caseSensitive"] : nullptr;
        if (case_sensitive && !case_sensitive->is_boolean()) fail("A confidential keyword declares a non-boolean caseSensitive.");
        Entry out;
        if (is_object && entry.contains("id") && entry["id"].is_string()) out.candidate_id = js::trim(entry["id"].get<std::string>());
        out.case_sensitive = case_sensitive && case_sensitive->get<bool>();
        const std::string trimmed = js::trim(value->get<std::string>());
        out.value = out.case_sensitive ? trimmed : js::to_lower_case(trimmed);
        if (category) out.category = category->get<std::string>();
        if (match && (*match == "word" || *match == "token")) out.match = match->get<std::string>();
        entries.push_back(std::move(out));
    }
    std::vector<std::string> confidential_values;
    for (const auto& entry : entries) confidential_values.push_back(js::to_lower_case(entry.value));
    std::map<std::string, int> candidate_counts;
    for (const auto& entry : entries)
        if (entry.candidate_id && !entry.candidate_id->empty()) ++candidate_counts[*entry.candidate_id];
    std::set<std::string> reserved;
    for (const auto& entry : entries) {
        if (!entry.candidate_id) continue;
        const std::string& id = *entry.candidate_id;
        const std::string lower_id = js::to_lower_case(id);
        const bool leaks = std::any_of(confidential_values.begin(), confidential_values.end(),
                                       [&](const std::string& value) { return lower_id.find(value) != std::string::npos; });
        if (is_safe_term_id(id) && !leaks && candidate_counts[id] == 1) reserved.insert(id);
    }
    std::set<std::string> used;
    int next_fallback = 1;
    std::vector<ConfidentialTerm> terms;
    for (const auto& entry : entries) {
        const bool safe = entry.candidate_id && reserved.count(*entry.candidate_id) && !used.count(*entry.candidate_id);
        std::string label = safe ? *entry.candidate_id : std::string();
        if (!safe) {
            do {
                label = "term:" + std::to_string(next_fallback);
                ++next_fallback;
            } while (reserved.count(label) || used.count(label));
        }
        used.insert(label);
        terms.push_back({label, entry.value, entry.category, entry.match, entry.case_sensitive});
    }
    std::stable_sort(terms.begin(), terms.end(), [](const ConfidentialTerm& a, const ConfidentialTerm& b) {
        return js::utf16_length(a.value) > js::utf16_length(b.value);
    });
    return terms;
}

std::optional<ConfidentialPolicy> load_confidential_policy(const std::optional<std::string>& path) {
    if (!path || path->empty()) return std::nullopt;
    const Json parsed = read_terms_file(*path);
    ConfidentialPolicy policy;
    policy.terms = normalize_confidential_terms(parsed);
    if (policy.terms.empty()) fail("The confidential terms file must contain at least one valid keyword.");
    normalize_enforcement(parsed, policy);
    policy.categories = normalize_category_modes(parsed.contains("categories") ? parsed["categories"] : Json(),
                                                 !parsed.contains("categories"));
    policy.workspace_roots = normalize_workspace_roots(parsed.contains("workspaceRoots") ? parsed["workspaceRoots"] : Json(),
                                                       !parsed.contains("workspaceRoots"));
    return policy;
}

bool is_confidential_terms_enforced(const ConfidentialPolicy* policy, const Json& repository) {
    if (!policy || policy->enforcement_mode != "enforce-except") return false;
    return !is_excepted_repository(policy, repository);
}

bool is_confidential_kind_enforced(const ConfidentialPolicy* policy, const Json& repository,
                                   const std::optional<std::string>& kind) {
    if (!kind || kind->empty()) return is_confidential_terms_enforced(policy, repository);
    if (!policy || !policy->categories.is_object() || !policy->categories.contains(*kind)) return false;
    return policy->categories[*kind] == "enforce" && !is_excepted_repository(policy, repository);
}

std::optional<std::string> confidential_terms_path(const Json& env) {
    if (!env.is_object() || !env.contains("REVISOR_CONFIDENTIAL_TERMS_FILE")) return std::nullopt;
    const Json& value = env["REVISOR_CONFIDENTIAL_TERMS_FILE"];
    if (!value.is_string()) return std::nullopt;
    std::string trimmed = js::trim(value.get<std::string>());
    if (trimmed.empty()) return std::nullopt;
    return trimmed;
}

Json scan_added_diff_for_confidential_terms(const Json& unified_diff, const std::vector<ConfidentialTerm>& terms,
                                            const ScanOptions& options) {
    const bool has_terms = !terms.empty();
    const bool has_detectors = !options.detectors.empty();
    if (!has_terms && !has_detectors) {
        return Json{{"findings", Json::array()}, {"totalFindings", 0}, {"totalFiles", 0}, {"truncated", false}, {"scanned", false}};
    }
    if (!unified_diff.is_string()) js::throw_type_error("Confidential term scan requires a unified diff string.");

    Json findings = Json::array();
    std::set<std::string> seen;
    std::set<std::string> matched_paths;
    std::map<std::string, std::string> redacted_paths;
    std::size_t total = 0;
    std::size_t excluded = 0;

    const auto add = [&](const std::string& term_id, const std::string& finding_path, double line, bool redact_path,
                         const std::optional<std::string>& kind, const std::string& line_text) {
        if (host_finding_excluded(options.exclusions, kind, finding_path, line_text)) {
            ++excluded;
            return;
        }
        std::string key = term_id;
        key += '\0';
        key += finding_path;
        key += '\0';
        key += lapilli::json::stringify(js::number(line));
        if (!seen.insert(key).second) return;
        matched_paths.insert(finding_path);
        ++total;
        if (findings.size() < kMaxFindings) {
            if (redact_path && !redacted_paths.count(finding_path))
                redacted_paths.emplace(finding_path, "[redacted-path:" + std::to_string(redacted_paths.size() + 1) + "]");
            const auto redacted = redacted_paths.find(finding_path);
            findings.push_back(finding_json(term_id, redacted != redacted_paths.end() ? redacted->second : finding_path, line, kind));
        }
    };

    const auto scan_path = [&](const std::optional<std::string>& candidate) {
        if (!candidate || candidate->empty()) return;
        const std::string lowered = js::to_lower_case(*candidate);
        for (const auto& term : terms)
            if (term_matches_prepared(*candidate, lowered, term)) add(term.id, *candidate, 0, true, term.category, "");
    };

    if (options.changed_paths.is_array()) {
        for (const Json& changed : options.changed_paths)
            if (changed.is_string()) scan_path(changed.get<std::string>());
    }

    static const js::JsRegex unsafe_path(R"([\u0000-\u001f\u007f])");
    std::optional<std::string> path;
    double added_line = 0;
    bool in_hunk = false;
    for (const std::string& diff_line : js::split_lines(unified_diff.get<std::string>())) {
        if (lapilli::text::starts_with(diff_line, "diff --git ")) {
            path.reset();
            in_hunk = false;
            continue;
        }
        if (!in_hunk && lapilli::text::starts_with(diff_line, "+++ ")) {
            path = diff_path(std::string_view(diff_line).substr(4));
            scan_path(path);
            continue;
        }
        if (const auto hunk = hunk_header().exec(diff_line)) {
            added_line = std::strtod(hunk->groups.at(1).value().c_str(), nullptr);
            in_hunk = true;
            continue;
        }
        if (!in_hunk || lapilli::text::starts_with(diff_line, "\\ No newline")) continue;
        if (lapilli::text::starts_with(diff_line, "+")) {
            const std::string content = diff_line.substr(1);
            const std::string finding_path = path.value_or("[unparsed-diff-path]");
            const bool redact = redacted_paths.count(finding_path) > 0 || unsafe_path.test(finding_path);
            const std::string lowered = terms.empty() ? std::string() : js::to_lower_case(content);
            for (const auto& term : terms)
                if (term_matches_prepared(content, lowered, term)) add(term.id, finding_path, added_line, redact, term.category, content);
            for (const auto& detector : options.detectors)
                if (contains_builtin(detector.kind, content)) add(detector.id, finding_path, added_line, redact, detector.kind, content);
            added_line += 1;
            continue;
        }
        if (!lapilli::text::starts_with(diff_line, "-")) added_line += 1;
    }

    Json result = Json::object();
    const bool truncated = total > findings.size();
    result["findings"] = std::move(findings);
    result["totalFindings"] = total;
    result["totalFiles"] = matched_paths.size();
    result["truncated"] = truncated;
    result["excludedFindings"] = excluded;
    result["scanned"] = true;
    return result;
}

std::optional<std::string> confidential_terms_advisory(const Json& result) {
    if (!result.is_object() || !result.contains("scanned") || result["scanned"] != true) return std::nullopt;
    const Json& total = result.contains("totalFindings") ? result["totalFindings"] : Json();
    if (total.is_number() && total.get<double>() == 0) return std::nullopt;
    const Json findings = result.contains("findings") && result["findings"].is_array() ? result["findings"] : Json::array();
    std::vector<std::string> paths;
    for (const Json& finding : findings) {
        const std::string path = finding.contains("path") && finding["path"].is_string() ? finding["path"].get<std::string>() : "";
        if (std::find(paths.begin(), paths.end(), path) == paths.end()) paths.push_back(path);
    }
    std::string shown;
    for (std::size_t k = 0; k < paths.size() && k < 5; ++k) shown += (k ? ", " : "") + paths[k];
    const Json& files = result.contains("totalFiles") ? result["totalFiles"] : Json();
    const bool integer_files = files.is_number_integer() || files.is_number_unsigned() ||
                               (files.is_number_float() && std::floor(files.get<double>()) == files.get<double>() &&
                                std::isfinite(files.get<double>()));
    const double total_files = integer_files ? files.get<double>() : static_cast<double>(paths.size());
    const std::string files_text = integer_files ? number_text(js::number(total_files)) : std::to_string(paths.size());
    return "公開できない語を含む追加差分: " + number_text(total) + " 箇所 / " + files_text + " ファイル" + " (" + shown +
           (total_files > static_cast<double>(std::min<std::size_t>(paths.size(), 5)) ? ", ..." : "") + ")" +
           kind_breakdown(findings);
}

Json scan_text_for_confidential_terms(const Json& text, const std::vector<ConfidentialTerm>& terms, const std::string& label,
                                      const std::vector<HostDetector>& detectors,
                                      const std::optional<std::vector<std::string>>& exclusions) {
    Json findings = Json::array();
    if (!text.is_string() || text.get<std::string>().empty()) return findings;
    const auto lines = js::split_lines(text.get<std::string>());
    for (std::size_t index = 0; index < lines.size(); ++index) {
        const std::string& line = lines[index];
        const std::string lowered = js::to_lower_case(line);
        for (const auto& term : terms) {
            if (!term_matches_prepared(line, lowered, term) || host_finding_excluded(exclusions, term.category, label, line)) continue;
            findings.push_back(finding_json(term.id, label, static_cast<double>(index + 1), term.category));
        }
        for (const auto& detector : detectors) {
            if (contains_builtin(detector.kind, line) && !host_finding_excluded(exclusions, detector.kind, label, line))
                findings.push_back(finding_json(detector.id, label, static_cast<double>(index + 1), detector.kind));
        }
    }
    return findings;
}

std::optional<std::string> configured_confidential_terms_advisory(const Json& unified_diff, const Json& changed_paths,
                                                                  const Json& env) {
    try {
        const auto policy = load_confidential_policy(confidential_terms_path(env));
        if (!policy || !unified_diff.is_string()) return std::nullopt;
        ScanOptions options;
        options.changed_paths = changed_paths;
        return confidential_terms_advisory(scan_added_diff_for_confidential_terms(unified_diff, policy->terms, options));
    } catch (...) {
        // Configuration paths and parser diagnostics can themselves disclose private data.
        return kConfidentialConfigurationFailure;
    }
}

Json configured_confidential_terms_outcome(const Json& unified_diff, const Json& changed_paths, const Json& pull_request,
                                           const Json& repository, const Json& env) {
    std::optional<ConfidentialPolicy> policy;
    try {
        policy = load_confidential_policy(confidential_terms_path(env));
    } catch (...) {
        return Json{{"advisory", nullptr}, {"reason", kConfidentialConfigurationFailure}};
    }
    if (!policy || !unified_diff.is_string()) return Json{{"advisory", nullptr}, {"reason", nullptr}};
    const ActiveMatchers active = active_matchers(*policy);
    ScanOptions options;
    options.changed_paths = changed_paths;
    options.detectors = active.detectors;
    options.exclusions = active.workspace_roots;
    const Json diff_result = scan_added_diff_for_confidential_terms(unified_diff, active.terms, options);
    const Json title = pull_request.is_object() && pull_request.contains("title") ? pull_request["title"] : Json();
    const Json body = pull_request.is_object() && pull_request.contains("body") ? pull_request["body"] : Json();
    const Json text_findings = pull_request_text_findings(title, body, active);
    FindingGroup enforced, advisory;
    for (const Json& finding : diff_result["findings"])
        add_to_group(is_confidential_kind_enforced(&*policy, repository, kind_of(finding)) ? enforced : advisory, finding);
    for (const Json& finding : text_findings)
        add_to_group(is_confidential_kind_enforced(&*policy, repository, kind_of(finding)) ? enforced : advisory, finding);
    // Findings dropped by the cap have no known kind: they count as plain terms.
    const std::size_t dropped = diff_result["totalFindings"].get<std::size_t>() - diff_result["findings"].size();
    if (dropped > 0) (is_confidential_terms_enforced(&*policy, repository) ? enforced : advisory).total += dropped;
    const auto blocked = summarize_group(enforced);
    const auto advised = summarize_group(advisory);
    Json out = Json::object();
    out["advisory"] = advised ? Json(*advised) : Json();
    out["reason"] = blocked ? Json(*blocked + " — 公開できない語を消してから再提出してください") : Json();
    return out;
}

void assert_commit_message_free_of_confidential_terms(const Json& repository, const Json& title, const Json& body,
                                                      const Json& env) {
    std::optional<ConfidentialPolicy> policy;
    try {
        policy = load_confidential_policy(confidential_terms_path(env));
    } catch (...) {
        fail("Merge blocked: the confidential term check could not run. Check its configuration.");
    }
    if (!policy) return;
    const ActiveMatchers active = active_matchers(*policy);
    std::vector<std::string> term_ids;
    std::size_t count = 0;
    for (const Json& finding : pull_request_text_findings(title, body, active)) {
        if (!is_confidential_kind_enforced(&*policy, repository, kind_of(finding))) continue;
        ++count;
        const std::string id = finding["termId"].get<std::string>();
        if (std::find(term_ids.begin(), term_ids.end(), id) == term_ids.end()) term_ids.push_back(id);
    }
    if (count == 0) return;
    std::string joined;
    for (std::size_t k = 0; k < term_ids.size(); ++k) joined += (k ? ", " : "") + term_ids[k];
    fail("Merge blocked: the squash commit message contains " + std::to_string(count) +
         " confidential term occurrence(s) (" + joined + "). Remove them from the local PR title and body, then merge again.");
}

Json confidential_term_to_json(const ConfidentialTerm& term) {
    Json out = Json::object();
    out["id"] = term.id;
    out["value"] = term.value;
    if (term.category && !term.category->empty()) out["category"] = *term.category;
    if (term.match) out["match"] = *term.match;
    if (term.case_sensitive) out["caseSensitive"] = true;
    return out;
}

ConfidentialTerm confidential_term_from_json(const Json& value) {
    if (!value.is_object() || !value.contains("value") || !value["value"].is_string())
        js::throw_type_error("A confidential term needs a string value in revisor-native eval.");
    ConfidentialTerm term;
    term.id = value.contains("id") && value["id"].is_string() ? value["id"].get<std::string>() : "";
    term.value = value["value"].get<std::string>();
    if (value.contains("category") && value["category"].is_string()) term.category = value["category"].get<std::string>();
    if (value.contains("match") && value["match"].is_string()) term.match = value["match"].get<std::string>();
    term.case_sensitive = value.contains("caseSensitive") && value["caseSensitive"] == true;
    return term;
}

Json confidential_policy_to_json(const ConfidentialPolicy& policy) {
    Json terms = Json::array();
    for (const auto& term : policy.terms) terms.push_back(confidential_term_to_json(term));
    Json enforcement = Json::object();
    enforcement["mode"] = policy.enforcement_mode;
    enforcement["exceptRepositories"] = policy.except_repositories;
    Json out = Json::object();
    out["terms"] = std::move(terms);
    out["enforcement"] = std::move(enforcement);
    out["categories"] = policy.categories;
    out["workspaceRoots"] = policy.workspace_roots;
    return out;
}

} // namespace revisor::logic
