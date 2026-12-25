// Domain: review-gate
#include "worker/security_scan.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/one_shot.hpp"
#include "worker/support.hpp"
#include "worker/workspace.hpp"

#include <filesystem>
#include <stdexcept>

namespace revisor::worker {

using namespace detail;

namespace {

namespace one_shot = lapilli::one_shot;
namespace stdfs = std::filesystem;

bool is_object_like(const Json* value) { return value != nullptr && (value->is_object() || value->is_array()); }

constexpr std::size_t kMaxFindings = 100;
constexpr std::size_t kMaxTextLength = 200;
const char* const kStateDirVar = "CODEX_SECURITY_STATE_DIR";

std::optional<int> severity_rank(const std::string& name) {
    const std::string lowered = js::to_lower_case(name);
    if (lowered == "critical") return 4;
    if (lowered == "high") return 3;
    if (lowered == "medium") return 2;
    if (lowered == "low") return 1;
    return std::nullopt;
}

Json finding_text(const Json* value) {
    if (value == nullptr || !value->is_string()) return Json(nullptr);
    const std::string trimmed = js::trim(value->get<std::string>());
    if (trimmed.empty()) return Json(nullptr);
    return js::slice_units(trimmed, kMaxTextLength);
}

Json first_text(std::initializer_list<const Json*> values) {
    for (const Json* value : values) {
        Json text = finding_text(value);
        if (!text.is_null()) return text;
    }
    return Json(nullptr);
}

std::optional<Json> sanitize_finding(const Json& finding) {
    if (!is_object_like(&finding)) return std::nullopt;
    const Json* location_value = member(&finding, "location");
    static const Json empty = Json::object();
    const Json* location = is_object_like(location_value) ? location_value : &empty;
    Json line(nullptr);
    for (const Json* candidate : {member(&finding, "line"), member(&finding, "startLine"), member(location, "line"),
                                  member(location, "startLine")})
        if (is_integer(candidate)) {
            line = *candidate;
            break;
        }
    Json out = Json::object();
    Json severity = finding_text(member(&finding, "severity"));
    out["severity"] = severity.is_null() ? Json("unknown") : severity;
    Json rule = first_text({member(&finding, "rule"), member(&finding, "title"), member(&finding, "name")});
    out["rule"] = rule.is_null() ? Json("unspecified") : rule;
    Json file = first_text({member(&finding, "file"), member(&finding, "path"), member(location, "file"),
                            member(location, "path")});
    out["file"] = file.is_null() ? Json("unknown") : file;
    out["line"] = line;
    return out;
}

struct Extracted {
    std::size_t total = 0;
    Json findings = Json::array();
};

std::optional<Extracted> extract_findings(const std::string& stdout_text, const Json* fail_on_severity) {
    auto parsed = try_parse(stdout_text);
    if (!parsed) return std::nullopt;
    const Json* findings = member(&*parsed, "findings");
    const Json* results = member(&*parsed, "results");
    const Json* list = nullptr;
    for (const Json* candidate : {member(findings, "findings"), findings, member(results, "findings"), results})
        if (js::is_array(candidate)) {
            list = candidate;
            break;
        }
    if (list == nullptr) return std::nullopt;
    const int threshold = severity_rank(js::to_string(fail_on_severity)).value_or(1);
    Extracted out;
    for (const Json& item : *list) {
        auto finding = sanitize_finding(item);
        if (!finding) continue;
        const auto rank = severity_rank((*finding)["severity"].get<std::string>());
        if (rank && *rank < threshold) continue;
        ++out.total;
        if (out.findings.size() < kMaxFindings) out.findings.push_back(*finding);
    }
    return out;
}

/** String#toUpperCase for the characters that can make an environment name ASCII. */
std::string upper_name(std::string_view key) {
    std::string out;
    for (const char32_t cp : js::code_points(key)) {
        if (cp >= 'a' && cp <= 'z') out += static_cast<char>(cp - 32);
        else if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp == 0x0131) out += 'I';
        else if (cp == 0x017F) out += 'S';
        else out += "\x80";
    }
    return out;
}

EnvList scan_env(const std::string& state_dir) {
    EnvList env;
    for (const auto& entry : process_env())
        if (upper_name(entry.first) != kStateDirVar) env.push_back(entry);
    env.emplace_back(kStateDirVar, state_dir);
    return env;
}

bool is_security_model(const std::string& value) {
    if (value.empty()) return true;
    if (value.size() > 64) return false;
    const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (!alnum(value[0])) return false;
    for (std::size_t i = 1; i < value.size(); ++i)
        if (!alnum(value[i]) && value[i] != '.' && value[i] != '_' && value[i] != '-') return false;
    return true;
}

void remove_tree(const std::string& path) {
    std::error_code error;
    stdfs::remove_all(lapilli::fs::from_utf8(path), error);
}

} // namespace

Json skipped_security_scan(const std::string& reason) {
    Json out = Json::object();
    out["status"] = "skipped";
    out["reason"] = reason;
    out["failOnSeverity"] = nullptr;
    out["totalFindings"] = 0;
    out["findings"] = Json::array();
    return out;
}

Json run_security_scan(const std::string& worktree_path, const std::string& diff_base, const Json& settings,
                       long long timeout_ms) {
    if (!js::truthy(member(&settings, "securityScanEnabled"))) return skipped_security_scan("disabled by settings");
    const Json* model_setting = member(&settings, "securityScanModel");
    std::string model;
    if (js::truthy(model_setting))
        model = one_shot::resolve_model(js::to_string(model_setting), one_shot::Provider::codex, process_env());
    if (!is_security_model(model)) throw std::runtime_error("Invalid resolved security scan model.");
    const Json* fail_on = member(&settings, "securityFailOnSeverity");
    const std::string output_dir = make_scratch_dir("revisor-security-scan-", settings);
    std::optional<std::string> state_dir;
    ProcessResult result;
    try {
        state_dir = make_scratch_dir("revisor-security-state-", settings);
        std::vector<std::string> args{"scan",     worktree_path, "--diff", diff_base, "--json", "--effort",
                                      js::to_string(member(&settings, "securityScanEffort"))};
        if (!model.empty()) {
            args.emplace_back("--model");
            args.push_back(model);
        }
        for (std::string arg : {std::string("--auth"), std::string("chatgpt"), std::string("--output-dir"), output_dir,
                                std::string("--fail-on-severity"), js::to_string(fail_on), std::string("--max-cost"),
                                js::to_string(member(&settings, "securityMaxCostUsd"))})
            args.push_back(std::move(arg));
        result = run_named_cli("codex-security", args, worktree_path, "", std::chrono::milliseconds(timeout_ms),
                               scan_env(*state_dir));
    } catch (...) {
        if (state_dir) remove_tree(*state_dir);
        remove_tree(output_dir);
        throw;
    }
    if (state_dir) remove_tree(*state_dir);
    remove_tree(output_dir);
    // base = { reason: null, failOnSeverity, totalFindings: 0, findings: [] }; an undefined
    // failOnSeverity drops out of the JSON.
    Json out = Json::object();
    out["reason"] = nullptr;
    if (fail_on != nullptr) out["failOnSeverity"] = *fail_on;
    out["totalFindings"] = 0;
    out["findings"] = Json::array();
    if (result.exit_code && *result.exit_code == 0) {
        out["status"] = "passed";
        return out;
    }
    if (result.exit_code && *result.exit_code == 1) {
        const auto extracted = extract_findings(result.stdout_text, fail_on);
        // {...base, status, reason, totalFindings, findings}: status is appended, the rest are
        // overwritten where base put them.
        out["status"] = "findings";
        out["reason"] = extracted ? (extracted->total == 0
                                         ? Json("the scan report listed no finding at or above the threshold")
                                         : Json(nullptr))
                                  : Json("the scan report could not be read");
        out["totalFindings"] = extracted ? std::max<std::size_t>(extracted->total, 1) : 1;
        out["findings"] = extracted ? extracted->findings : Json::array();
        return out;
    }
    out["status"] = "error";
    out["reason"] = !result.exit_code ? std::string("codex-security did not finish (timeout or spawn failure)")
                                      : "codex-security exited with code " + std::to_string(*result.exit_code);
    return out;
}

} // namespace revisor::worker
