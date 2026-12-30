// Domain: review-report
#include "worker/review_report.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "logic/leakage.hpp"
#include "worker/support.hpp"

#include <cmath>

namespace revisor::worker {

using namespace detail;

namespace {

bool is_finite_number(const Json* value) {
    return value != nullptr && value->is_number() && std::isfinite(value->get<double>());
}

Json redact_strings(const Json& value) {
    if (value.is_string()) return logic::redact_secret_lines(value.get<std::string>());
    if (value.is_array()) {
        Json out = Json::array();
        for (const Json& item : value) out.push_back(redact_strings(item));
        return out;
    }
    if (value.is_object()) {
        Json out = Json::object();
        for (const auto& [key, item] : value.items()) out[key] = redact_strings(item);
        return out;
    }
    return value;
}

std::string safe_text(const Json* value) {
    if (value != nullptr && value->is_string()) return logic::redact_secret_lines(value->get<std::string>());
    return lapilli::json::stringify(redact_strings(js::nullish(value) ? Json(nullptr) : *value));
}

Json behavior_block(const Json* ci) {
    Json out = Json::object();
    Json runs = Json::array();
    if (js::is_array(ci))
        for (const Json& item : *ci)
            if (js::is_string(member(&item, "domain"))) runs.push_back(item);
    if (runs.empty()) {
        bool ledger_present = false;
        bool registered = false;
        if (js::is_array(ci))
            for (const Json& item : *ci) {
                const Json* present = member(&item, "augurLedgerPresent");
                if (present != nullptr && present->is_boolean() && present->get<bool>()) ledger_present = true;
                if (js::equals(member(&item, "testSelectionMode"), "registered-non-code")) registered = true;
            }
        out["status"] = ledger_present ? (registered ? "登録検査（コードドメイン不要）" : "台帳あり・実行不能") : "台帳未整備";
        out["runs"] = Json::array();
        return out;
    }
    out["status"] = "記録済み";
    Json mapped = Json::array();
    for (const Json& run_item : runs) {
        Json row = Json::object();
        row["domain"] = run_item["domain"];
        for (const char* key : {"passed", "failed", "durationMs"}) {
            const Json* value = member(&run_item, key);
            row[key] = is_finite_number(value) ? *value : Json(0);
        }
        const Json* run_id = member(&run_item, "runId");
        row["runId"] = js::nullish(run_id) ? Json(nullptr) : *run_id;
        mapped.push_back(row);
    }
    out["runs"] = mapped;
    return out;
}

Json experience_block(const Json* ci) {
    const Json* experience = nullptr;
    if (js::is_array(ci))
        for (const Json& item : *ci) {
            const Json* value = member(&item, "experience");
            if (js::truthy(value)) {
                experience = value;
                break;
            }
        }
    Json out = Json::object();
    if (js::equals(member(experience, "status"), "recorded")) {
        out["status"] = "記録済み";
        if (const Json* count = member(experience, "count")) out["count"] = *count;
        return out;
    }
    out["status"] = "未確認";
    out["count"] = 0;
    return out;
}

bool iso_utc(const std::string& at) {
    const auto digits = [&](std::size_t from, std::size_t count) {
        for (std::size_t i = from; i < from + count; ++i)
            if (i >= at.size() || at[i] < '0' || at[i] > '9') return false;
        return true;
    };
    if (at.size() != 20 && at.size() != 24) return false;
    if (!digits(0, 4) || at[4] != '-' || !digits(5, 2) || at[7] != '-' || !digits(8, 2) || at[10] != 'T' ||
        !digits(11, 2) || at[13] != ':' || !digits(14, 2) || at[16] != ':' || !digits(17, 2))
        return false;
    if (at.size() == 20) return at[19] == 'Z';
    return at[19] == '.' && digits(20, 3) && at[23] == 'Z';
}

std::string iso_time(const Json* value) {
    const std::string at = js::nullish(value) ? std::string() : js::to_string(value);
    if (!iso_utc(at)) type_error("Review report entries require an ISO UTC timestamp.");
    return at;
}

Json or_empty_array(const Json* value) { return js::nullish(value) ? Json::array() : *value; }

} // namespace

Json redacted_reviewer_output(const Json* value) {
    if (!js::is_string(value) || js::trim(value->get<std::string>()).empty()) return Json(nullptr);
    return logic::redact_secret_lines(value->get<std::string>());
}

Json review_block_lines(const Json* ci) {
    const Json behavior = behavior_block(ci);
    Json lines = Json::array();
    if (behavior["runs"].empty()) {
        lines.push_back("動作ブロック: " + behavior["status"].get<std::string>());
    } else {
        for (const Json& run_item : behavior["runs"]) {
            const Json& run_id = run_item["runId"];
            lines.push_back("動作ブロック: " + js::to_string(&run_item["domain"]) + " / passed " +
                            js::to_string(&run_item["passed"]) + " / failed " + js::to_string(&run_item["failed"]) + " / " +
                            js::to_string(&run_item["durationMs"]) + "ms / runId " +
                            (run_id.is_null() ? std::string("未確認") : js::to_string(&run_id)));
        }
    }
    const Json experience = experience_block(ci);
    if (experience["status"] == "記録済み")
        lines.push_back("体験ブロック: evidence " + js::to_string(member(&experience, "count")) + " 件");
    else
        lines.push_back("体験ブロック: 未確認");
    return lines;
}

Json update_review_report(const Json* report, const Json* entry, const Json* options) {
    const auto pick = [&](std::string_view key) {
        const Json* own = member(options, key);
        if (!js::nullish(own)) return js::to_string(own);
        const Json* stored = member(report, key);
        return js::nullish(stored) ? std::string() : js::to_string(stored);
    };
    const std::string attempt_id = pick("attemptId");
    const std::string head_sha = pick("headSha");
    if (attempt_id.empty() || head_sha.empty()) type_error("Review reports require an attempt id and head SHA.");
    const Json* id = js::truthy(entry) ? member(entry, "id") : nullptr;
    if (!js::truthy(entry) || !js::is_string(id) || id->get<std::string>().empty())
        type_error("Review report entries require a stable id.");
    Json next = Json::object();
    next["id"] = *id;
    const Json* kind = member(entry, "kind");
    next["kind"] = js::nullish(kind) ? std::string("review") : js::to_string(kind);
    const Json* label = member(entry, "label");
    next["label"] = safe_text(js::nullish(label) ? id : label);
    const Json* status = member(entry, "status");
    next["status"] = js::nullish(status) ? std::string("unknown") : js::to_string(status);
    next["at"] = iso_time(member(entry, "at"));
    next["content"] = safe_text(member(entry, "content"));
    Json entries = Json::array();
    const Json* stored = member(report, "entries");
    const Json* version = member(report, "version");
    if (js::is_array(stored) && version != nullptr && version->is_number() && version->get<double>() == 1 &&
        js::equals(member(report, "attemptId"), attempt_id) && js::equals(member(report, "headSha"), head_sha)) {
        for (const Json& item : *stored)
            if (!js::equals(member(&item, "id"), id->get<std::string>())) entries.push_back(item);
    }
    entries.push_back(next);
    Json out = Json::object();
    out["version"] = 1;
    out["attemptId"] = attempt_id;
    out["headSha"] = head_sha;
    out["entries"] = entries;
    return out;
}

Json create_review_report(const Json& input) {
    Json entry = Json::object();
    entry["id"] = "review-queued";
    entry["kind"] = "review";
    entry["label"] = "Review queued";
    entry["status"] = "queued";
    if (const Json* at = member(&input, "at")) entry["at"] = *at;
    const Json* content = member(&input, "content");
    entry["content"] = content == nullptr ? Json("Review queued.") : *content;
    Json options = Json::object();
    for (const char* key : {"attemptId", "headSha"})
        if (const Json* value = member(&input, key)) options[key] = *value;
    return update_review_report(nullptr, &entry, &options);
}

Json review_report_entry(const Json* stage, const Json* payload) {
    Json out = Json::object();
    if (js::equals(stage, "tests")) {
        const Json* ci = member(payload, "ci");
        out["kind"] = "check";
        out["label"] = "動作ブロック・体験ブロック";
        out["content"] = Json{{"動作ブロック", behavior_block(ci)}, {"体験ブロック", experience_block(ci)}};
        return out;
    }
    if (js::equals(stage, "anatomia")) {
        const Json* analysis = member(payload, "analysis");
        Json content = Json::object();
        const Json* domains = member(member(analysis, "domain"), "targetDomains");
        if (js::nullish(domains)) {
            content["domains"] = Json::array();
        } else {
            if (!domains->is_array()) type_error("analysis?.domain?.targetDomains?.map is not a function");
            Json names = Json::array();
            for (const Json& item : *domains) names.push_back(or_null(read_property(&item, "name")));
            content["domains"] = names;
        }
        content["verify"] = or_null(member(member(analysis, "architecture"), "verify"));
        content["changedViolations"] = or_empty_array(member(member(analysis, "architecture"), "changedViolations"));
        content["changedFunctions"] = or_empty_array(member(member(analysis, "quality"), "changedFunctions"));
        out["kind"] = "check";
        out["label"] = "Anatomia analysis";
        out["content"] = content;
        return out;
    }
    if (js::equals(stage, "security")) {
        out["kind"] = "check";
        out["label"] = "Security scan";
        out["content"] = or_null(member(payload, "security"));
        return out;
    }
    Json content = Json::object();
    for (const char* key : {"reviewer", "plan", "reviewerOutput", "antipatterns"}) content[key] = or_null(member(payload, key));
    out["kind"] = "review";
    out["label"] = "Reviewer assessment";
    out["content"] = content;
    return out;
}

Json final_review_report_entry(const Json* result, const Json* error) {
    Json out = Json::object();
    if (js::truthy(error)) {
        out["kind"] = "outcome";
        out["label"] = "Review failed";
        out["status"] = "failed";
        out["content"] = *error;
        return out;
    }
    const bool passed = js::equals(member(result, "conclusion"), "success");
    Json content = Json::object();
    content["conclusion"] = or_null(member(result, "conclusion"));
    content["reasons"] = or_empty_array(member(result, "reasons"));
    content["advisories"] = or_empty_array(member(result, "advisories"));
    content["reviewer"] = or_null(member(result, "reviewer"));
    content["reviewerOutput"] = or_null(member(result, "reviewerOutput"));
    content["reusedStages"] = or_empty_array(member(result, "reusedStages"));
    content["security"] = or_null(member(result, "security"));
    content["ci"] = or_empty_array(member(result, "ci"));
    content["anatomiaGate"] = or_null(member(result, "anatomiaGate"));
    content["antipatterns"] = or_null(member(result, "antipatterns"));
    out["kind"] = "outcome";
    out["label"] = passed ? "Review completed" : "Review requires action";
    out["status"] = passed ? "passed" : "action_required";
    out["content"] = content;
    return out;
}

} // namespace revisor::worker
