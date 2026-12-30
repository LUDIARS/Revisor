// Domain: review-plan
#include "worker/review_strategy.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "logic/change_classification.hpp"
#include "worker/support.hpp"

#include <set>

namespace revisor::worker {

using namespace detail;

namespace {

std::optional<std::string> diff_path(const std::string& line) {
    static const js::JsRegex quoted(R"re(^diff --git "a\/(.+)" "b\/(.+)"$)re");
    static const js::JsRegex plain(R"(^diff --git a\/(.+) b\/(.+)$)");
    if (auto match = quoted.exec(line)) return match->groups[2];
    if (auto match = plain.exec(line)) return match->groups[2];
    return std::nullopt;
}

double setting_number(const Json* settings, std::string_view key, double fallback) {
    const Json* value = member(settings, key);
    return js::nullish(value) ? fallback : js::to_number(value);
}

} // namespace

int code_changed_lines(const Json* unified_diff) {
    const std::string text = js::nullish(unified_diff) ? "" : js::to_string(unified_diff);
    std::optional<std::string> path;
    int count = 0;
    for (const std::string& line : js::split_lines(text)) {
        if (auto next = diff_path(line)) path = next;
        if (!path || logic::classify_path(*path) != "code") continue;
        if (line.rfind("+++ ", 0) == 0 || line.rfind("--- ", 0) == 0) continue;
        if (!line.empty() && (line[0] == '+' || line[0] == '-')) count += 1;
    }
    return count;
}

int edited_domain_count(const Json* analysis) {
    const Json* targets = member(member(analysis, "domain"), "targetDomains");
    if (!js::is_array(targets)) return 0;
    std::set<std::string> names;
    std::size_t index = 0;
    for (const Json& domain : *targets) {
        Json storage;
        const Json* length = js::length_of(member(&domain, "changedAnchors"), storage);
        if (length != nullptr && js::to_number(length) > 0) {
            const Json* name = member(&domain, "name");
            names.insert(js::truthy(name) ? lapilli::json::stringify(*name)
                                          : lapilli::json::stringify(Json("unnamed:" + std::to_string(index))));
        }
        ++index;
    }
    return js::narrow<int>(names.size());
}

void assert_meaningful_review_diff(const Json* profile) {
    if (js::nullish(profile))
        js::throw_type_error("Cannot destructure property 'changedPaths' of '" + std::string(profile == nullptr ? "undefined" : "null")
                             + "' as it is " + (profile == nullptr ? "undefined" : "null") + ".");
    const Json* paths = member(profile, "changedPaths");
    if (!js::is_array(paths) || paths->empty())
        plain_error("Review diff is empty; verify the registered base branch before retrying.");
    const Json* diff = member(profile, "unifiedDiff");
    if (js::trim(js::nullish(diff) ? "" : js::to_string(diff)).empty())
        plain_error("Review diff has paths but no patch; verify the registered base branch before retrying.");
}

Json select_review_strategy(const Json* classification, const Json* unified_diff, const Json* analysis,
                            const Json* settings) {
    const int code_lines = code_changed_lines(unified_diff);
    const int domains = edited_domain_count(analysis);
    const double large_threshold = setting_number(settings, "largeReviewLineThreshold", 1'000);
    const double domain_threshold = setting_number(settings, "multiDomainReviewThreshold", 3);
    Json out = Json::object();
    auto effort = [](const char* level) {
        Json value = Json::object();
        value["effort"] = level;
        return value;
    };
    if (code_lines > large_threshold) {
        out["mode"] = "multi-agent";
        out["reason"] = "large-code-diff";
        out["codeChangedLines"] = code_lines;
        out["editedDomains"] = domains;
        out["investigator"] = effort("medium");
        out["judge"] = effort("high");
        return out;
    }
    const Json* code = member(member(classification, "counts"), "code");
    const double code_count = js::nullish(code) ? 0 : js::to_number(code);
    if (code_count > 0 && domains >= domain_threshold) {
        out["mode"] = "single-agent";
        out["reason"] = "multi-domain";
        out["codeChangedLines"] = code_lines;
        out["editedDomains"] = domains;
        out["judge"] = effort("high");
        return out;
    }
    out["mode"] = "single-agent";
    out["reason"] = js::truthy(member(classification, "codeDomainRequired")) ? "focused-code" : "non-code";
    out["codeChangedLines"] = code_lines;
    out["editedDomains"] = domains;
    out["judge"] = effort("medium");
    return out;
}

std::string investigation_prompt(const Json* request, const Json* analysis, const Json* unified_diff) {
    const std::string diff = is_string(unified_diff) ? unified_diff->get<std::string>() : js::to_string(unified_diff);
    return "You are the investigation agent in a two-agent pull-request review.\n\n"
           "Inspect only: do not edit files, run autofix, commit, push, or make the final gate decision.\n\n"
           "Find concrete correctness, security, architecture, test, and compatibility risks.\n\n"
           "Return concise evidence with file paths and suggested verification for the judgment agent.\n\n"
           "Repository: "
           + js::to_string(member(request, "repository")) + "\n\nPR: #" + js::to_string(member(request, "number"))
           + "\n\nAnatomia: " + (analysis == nullptr ? "undefined" : lapilli::json::stringify(*analysis)) + "\n\nDiff:\n\n"
           + js::slice_units(diff, 120'000);
}

} // namespace revisor::worker
