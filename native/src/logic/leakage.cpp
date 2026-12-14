#include "logic/leakage.hpp"

#include "common/js_regex.hpp"
#include "common/js_value.hpp"

#include "lapilli/text.hpp"

#include <cstdlib>
#include <optional>
#include <set>
#include <unordered_set>

namespace revisor::logic {
namespace {

using js::JsRegex;

constexpr std::size_t kMaxFindings = 100;

struct ContentRule {
    const char* rule;
    JsRegex pattern;
};

const std::vector<ContentRule>& content_rules() {
    static const std::vector<ContentRule> rules = [] {
        std::vector<ContentRule> list;
        list.push_back({"private-key", JsRegex(R"(-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----)")});
        list.push_back({"github-token", JsRegex(R"(\b(?:github_pat_[A-Za-z0-9_]{20,}|gh[pousr]_[A-Za-z0-9]{20,})\b)")});
        list.push_back({"aws-access-key", JsRegex(R"(\b(?:AKIA|ASIA)[A-Z0-9]{16}\b)")});
        list.push_back({"openai-api-key", JsRegex(R"(\bsk-(?:proj-)?[A-Za-z0-9_-]{20,}\b)")});
        list.push_back({"slack-token", JsRegex(R"(\bxox[baprs]-[A-Za-z0-9-]{10,}\b)")});
        list.push_back({"discord-webhook",
                        JsRegex(R"(https:\/\/(?:discord(?:app)?\.com)\/api\/webhooks\/\d+\/[A-Za-z0-9._-]{10,})")});
        return list;
    }();
    return rules;
}

const JsRegex& credential_assignment() {
    static const JsRegex re(
        R"(\b(?:api[_-]?key|secret|token|password|passwd|client[_-]?secret)\b\s*[:=]\s*["'`]([^"'`]{16,})["'`])", "i");
    return re;
}
const JsRegex& placeholder() {
    static const JsRegex re(R"((?:example|dummy|placeholder|change-?me|redacted|mock|process\.env|secrets\.|\$\{|<[^>]+>|your[_-]))", "i");
    return re;
}
const JsRegex& sensitive_path() {
    static const JsRegex re(
        R"((?:^|\/)(?:\.env(?:\.[^/]+)?|id_(?:rsa|dsa|ecdsa|ed25519)|credentials\.json|service-account[^/]*\.json|secrets?\.(?:json|ya?ml|toml)|[^/]+\.(?:key|p12|pfx|jks|keystore))$)",
        "i");
    return re;
}
const JsRegex& safe_env_template() {
    static const JsRegex re(R"((?:^|\/)\.env\.(?:example|sample|template)$)", "i");
    return re;
}
const JsRegex& hunk_header() {
    static const JsRegex re(R"(^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@)");
    return re;
}

std::optional<std::string> diff_path(std::string_view raw) {
    if (raw == "/dev/null") return std::nullopt;
    std::string value(raw);
    if (!value.empty() && value.front() == '"') {
        const auto parsed = lapilli::json::try_parse(value);
        if (!parsed || !parsed->is_string()) return std::nullopt;
        value = parsed->get<std::string>();
    }
    if (lapilli::text::starts_with(value, "b/")) return value.substr(2);
    return value;
}

bool is_embedded_credential(std::string_view line) {
    const auto match = credential_assignment().exec(line);
    if (!match) return false;
    const std::string value = match->groups.at(1).value_or("");
    if (placeholder().test(value)) return false;
    static const JsRegex lower("[a-z]"), upper("[A-Z]"), digit(R"(\d)"), other("[^A-Za-z0-9]");
    const int classes = int(lower.test(value)) + int(upper.test(value)) + int(digit.test(value)) + int(other.test(value));
    return lapilli::text::js_length(value) >= 24 || classes >= 3;
}

std::string safe_finding_path(const std::string& path) {
    return leak_rules_for_line(path).empty() ? path : std::string("[redacted-path]");
}

} // namespace

std::vector<std::string> leak_rules_for_line(std::string_view line) {
    std::vector<std::string> rules;
    const std::wstring units = js::to_units(line);
    for (const auto& rule : content_rules())
        if (rule.pattern.test_units(units)) rules.emplace_back(rule.rule);
    if (rules.empty() && is_embedded_credential(line)) rules.emplace_back("embedded-credential");
    return rules;
}

std::string redact_secret_lines(std::string_view text) {
    std::vector<std::string> out;
    for (const std::string& line : lapilli::text::js_split(text, "\n")) {
        const auto rules = leak_rules_for_line(line);
        if (rules.empty()) out.push_back(line);
        else out.push_back("[redacted: " + lapilli::text::js_join(rules, ", ") + "]");
    }
    return lapilli::text::js_join(out, "\n");
}

Json scan_text_for_leaks(std::string_view text, std::string_view path) {
    Json findings = Json::array();
    const auto lines = js::split_lines(text);
    for (std::size_t index = 0; index < lines.size() && findings.size() < kMaxFindings; ++index) {
        for (const std::string& rule : leak_rules_for_line(lines[index])) {
            Json finding = Json::object();
            finding["rule"] = rule;
            finding["path"] = std::string(path);
            finding["line"] = js::number(double(index + 1));
            findings.push_back(std::move(finding));
            if (findings.size() >= kMaxFindings) break;
        }
    }
    Json result = Json::object();
    const auto total = findings.size();
    result["findings"] = std::move(findings);
    result["totalFindings"] = total;
    return result;
}

Json scan_added_diff_for_leaks(std::string_view unified_diff) {
    Json findings = Json::array();
    std::unordered_set<std::string> finding_keys;
    std::set<std::string> sensitive_paths;
    std::optional<std::string> path;
    double added_line = 0;
    std::size_t scanned_added_lines = 0;
    std::size_t total_findings = 0;

    const auto add_finding = [&](const std::string& rule, const std::string& finding_path, double line) {
        std::string key = rule;
        key.push_back('\0');
        key += finding_path;
        key.push_back('\0');
        key += lapilli::json::number_to_js_string(line);
        if (!finding_keys.insert(key).second) return;
        ++total_findings;
        if (findings.size() < kMaxFindings) {
            Json finding = Json::object();
            finding["rule"] = rule;
            finding["path"] = safe_finding_path(finding_path);
            finding["line"] = js::number(line);
            findings.push_back(std::move(finding));
        }
    };

    for (const std::string& diff_line : js::split_lines(unified_diff)) {
        if (lapilli::text::starts_with(diff_line, "+++ ")) {
            path = diff_path(std::string_view(diff_line).substr(4));
            continue;
        }
        if (const auto hunk = hunk_header().exec(diff_line)) {
            added_line = std::strtod(hunk->groups.at(1).value().c_str(), nullptr);
            continue;
        }
        if (!path || lapilli::text::starts_with(diff_line, "\\ No newline")) continue;
        if (lapilli::text::starts_with(diff_line, "+")) {
            ++scanned_added_lines;
            if (sensitive_path().test(*path) && !safe_env_template().test(*path) && !sensitive_paths.count(*path)) {
                sensitive_paths.insert(*path);
                add_finding("sensitive-file", *path, added_line);
            }
            const std::string content = diff_line.substr(1);
            for (const std::string& rule : leak_rules_for_line(content)) add_finding(rule, *path, added_line);
            added_line += 1;
            continue;
        }
        if (!lapilli::text::starts_with(diff_line, "-")) added_line += 1;
    }

    Json result = Json::object();
    result["scannedAddedLines"] = scanned_added_lines;
    const bool truncated = total_findings > findings.size();
    result["findings"] = std::move(findings);
    result["truncated"] = truncated;
    result["totalFindings"] = total_findings;
    return result;
}

} // namespace revisor::logic
