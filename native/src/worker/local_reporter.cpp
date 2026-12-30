// Domain: pr-notification
#include "worker/local_reporter.hpp"

#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/risk_reassessment.hpp"
#include "worker/reporter_values.hpp"
#include "worker/review_report.hpp"

#include <vector>

namespace revisor::worker {

using namespace reporter_values;

namespace {

Json analysis_projection(const Json* result) {
    const Json* analysis = member(result, "analysis");
    if (!js::truthy(analysis)) return nullptr;
    Json out = Json::object();
    put(out, "domain", member(analysis, "domain"));
    put(out, "quality", member(analysis, "quality"));
    put(out, "architecture", member(analysis, "architecture"));
    put(out, "baselineComplexityScore", member(result, "baselineComplexityScore"));
    put(out, "baselineComplexityFunctionCount", member(result, "baselineComplexityFunctionCount"));
    put(out, "complexityScoreDelta", member(result, "complexityScoreDelta"));
    out["baselineFunctionComplexity"] = value_or(member(result, "baselineFunctionComplexity"), nullptr);
    out["complexityComparison"] = value_or(member(result, "complexityComparison"), nullptr);
    put(out, "source", member(result, "analysisSource"));
    return out;
}

Json anatomia_gate_projection(const Json* result) {
    const Json* gate = member(result, "anatomiaGate");
    if (!js::truthy(gate)) return nullptr;
    Json out = Json::object();
    put(out, "status", member(gate, "status"));
    put(out, "message", member(gate, "message"));
    const Json* reasons = member(gate, "reasons");
    out["reasons"] = js::is_array(reasons) ? *reasons : Json::array();
    const Json* advisories = member(gate, "advisories");
    out["advisories"] = js::is_array(advisories) ? *advisories : Json::array();
    return out;
}

std::string anatomia_gate_tone(const Json* status) {
    if (js::equals(status, "blocked")) return "error";
    if (js::equals(status, "passed")) return "ok";
    return "idle";
}

Json stage_outcome_projection(const Json* stage, const Json* payload) {
    Json out = Json::object();
    if (js::equals(stage, "anatomia")) {
        out["anatomia"] = analysis_projection(payload);
    } else if (js::equals(stage, "tests")) {
        out["ci"] = value_or(member(payload, "ci"), Json::array());
    } else if (js::equals(stage, "security")) {
        out["security"] = value_or(member(payload, "security"), nullptr);
    } else {
        out["reviewer"] = value_or(member(payload, "reviewer"), nullptr);
        out["reviewPlan"] = value_or(member(payload, "plan"), nullptr);
        out["reviewerOutput"] = value_or(member(payload, "reviewerOutput"), nullptr);
        out["antipatterns"] = value_or(member(payload, "antipatterns"), nullptr);
    }
    return out;
}

std::vector<Json> planned_review_stages(const Json& job) {
    const Json* request = member(&job, "request");
    std::vector<Json> stages;
    auto add = [&](const Json& stage) {
        for (const Json& existing : stages)
            if (js::strict_equals(&existing, &stage)) return;
        stages.push_back(stage);
    };
    const Json* targets = member(request, "verificationTargets");
    if (js::nullish(targets)) {
        for (const char* stage : {"anatomia", "tests", "security"}) add(Json(stage));
    } else {
        if (!targets->is_array() && !targets->is_string()) js::throw_type_error("job.request.verificationTargets is not iterable");
        if (targets->is_string()) {
            const std::string text = targets->get<std::string>();
            for (std::size_t i = 0; i < text.size();) {
                const unsigned char lead = static_cast<unsigned char>(text[i]);
                const std::size_t width = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
                add(Json(text.substr(i, width)));
                i += width;
            }
        } else {
            for (const Json& stage : *targets) add(stage);
        }
    }
    if (js::equals(member(request, "reviewMode"), "full")) add(Json("review"));
    return stages;
}

bool has_entry(const Json* report, const std::string& id) {
    for (const Json& entry : array_items(member(report, "entries")))
        if (js::equals(member(&entry, "id"), id)) return true;
    return false;
}

Json attempt_options(const Json* attempt_id, const Json* head_sha) {
    Json options = Json::object();
    put(options, "attemptId", attempt_id);
    put(options, "headSha", head_sha);
    return options;
}

Json finish_unrun_stages(const Json* report, const Json& job, const std::string& reason, const std::string& at) {
    Json next = report == nullptr ? Json(Json::value_t::discarded) : *report;
    const Json* request = member(&job, "request");
    for (const Json& stage : planned_review_stages(job)) {
        const std::string name = js::to_string(&stage);
        const std::string result_id = "stage:" + name + ":result";
        if (has_entry(ptr(next), result_id)) continue;
        const bool started = has_entry(ptr(next), "stage:" + name + ":start");
        Json entry = Json::object();
        entry["id"] = result_id;
        entry["kind"] = "check";
        entry["label"] = name + " check";
        entry["status"] = started ? "interrupted" : "skipped";
        entry["at"] = at;
        entry["content"] = started ? std::string("The stage started, but no completed checkpoint was recorded before the review ended.")
                                   : reason;
        const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
        next = update_review_report(ptr(next), &entry, &options);
    }
    for (const Json& entry : array_items(member(report, "entries"))) {
        const std::string id = js::to_string(member(&entry, "id"));
        if (id.rfind("ci:", 0) != 0 || id.size() < 6 || id.compare(id.size() - 6, 6, ":start") != 0) continue;
        const std::string result_id = id.substr(0, id.size() - 6) + ":result";
        if (has_entry(ptr(next), result_id)) continue;
        Json item = Json::object();
        item["id"] = result_id;
        item["kind"] = "check";
        put(item, "label", member(&entry, "label"));
        item["status"] = "interrupted";
        item["at"] = at;
        item["content"] = "The registered check started, but no result was recorded before the review ended.";
        next = update_review_report(ptr(next), &item, nullptr);
    }
    return next;
}

std::string checkpoint_status(const Json* stage, const Json* payload) {
    if (js::equals(stage, "security")) {
        const Json* status = member(member(payload, "security"), "status");
        return js::nullish(status) ? "unknown" : js::to_string(status);
    }
    return "passed";
}

bool is_review_stage(const Json* stage) {
    for (const Json& known : review_progress_stages())
        if (js::strict_equals(&known, stage)) return true;
    return false;
}

} // namespace

Json pending_review_projection() {
    Json out = Json::object();
    out["reviewedHeadSha"] = nullptr;
    out["reviewer"] = nullptr;
    out["reviewStages"] = nullptr;
    out["reusedStages"] = Json::array();
    out["mergeConflictAfterReview"] = nullptr;
    out["ci"] = Json::array();
    out["anatomia"] = nullptr;
    out["anatomiaGate"] = nullptr;
    out["leakage"] = nullptr;
    out["security"] = nullptr;
    out["reasons"] = Json::array();
    out["advisories"] = Json::array();
    out["humanQuestion"] = nullptr;
    out["reviewPlan"] = nullptr;
    out["reviewerOutput"] = nullptr;
    out["antipatterns"] = nullptr;
    out["mergeRisk"] = nullptr;
    out["runtimeVerification"] = nullptr;
    out["geniusGuidance"] = nullptr;
    out["autoMerge"] = nullptr;
    return out;
}

LocalPrReporter::LocalPrReporter(ReporterStore store, ReporterOptions options)
    : store_(std::move(store)), options_(std::move(options)) {
    if (!store_.update_pull_request || !store_.get_pull_request)
        js::throw_type_error("Local PR reporter requires a readable and writable state store.");
    if (!options_.now) options_.now = js::iso_now;
}

std::string LocalPrReporter::now() const { return options_.now(); }

bool LocalPrReporter::is_current(const Json& job) const {
    const Json* request = member(&job, "request");
    const Json pull_request = store_.get_pull_request(value_or(member(request, "localPrId"), Json()));
    if (!js::truthy(&pull_request)) return false;
    if (!js::strict_equals(member(&pull_request, "jobId"), member(&job, "id"))) return false;
    return same_head(member(&pull_request, "headSha"), member(request, "headSha"));
}

void LocalPrReporter::announce(const Json& local_pr_id) const {
    if (!options_.notify_completion) return;
    try {
        const Json pull_request = store_.get_pull_request(local_pr_id);
        if (js::truthy(&pull_request)) options_.notify_completion(pull_request);
    } catch (...) {
    }
}

void LocalPrReporter::announce_review_status(const std::string& event, const Json& local_pr_id) const {
    const Json pull_request = store_.get_pull_request(local_pr_id);
    const Json event_json = event;
    if (js::truthy(&pull_request) && store_.append_pull_request_event) {
        Json entry = Json::object();
        entry["event"] = event;
        entry["message"] = pull_request_lifecycle_message(&event_json, &pull_request);
        entry["tone"] = pull_request_lifecycle_tone(&event_json);
        store_.append_pull_request_event(local_pr_id, entry);
    }
    if (!options_.notify_review_status) return;
    try {
        if (js::truthy(&pull_request)) options_.notify_review_status(event, pull_request);
    } catch (...) {
    }
}

void LocalPrReporter::queued(const Json& job) {
    const Json* request = member(&job, "request");
    const Json local_pr_id = value_or(member(request, "localPrId"), Json());
    if (options_.journal) {
        const Json before = store_.get_pull_request(local_pr_id);
        const Json* previous = member(&before, "jobId");
        if (!js::nullish(previous) && !js::strict_equals(previous, member(&job, "id"))) superseded(*previous);
    }
    Json report_input = Json::object();
    put(report_input, "attemptId", member(&job, "id"));
    put(report_input, "headSha", member(request, "headSha"));
    report_input["at"] = now();
    report_input["content"] = "Review queued.";
    Json patch = Json::object();
    put(patch, "jobId", member(&job, "id"));
    patch["checkStatus"] = "queued";
    patch["reviewLane"] = value_or(member(request, "reviewLane"), "standard");
    patch["reviewReport"] = create_review_report(report_input);
    store_.update_pull_request(local_pr_id, patch);
    if (!options_.journal) return;
    Json fact = {{"type", "queued"}, {"lane", patch["reviewLane"]}};
    if (options_.jobs_ahead) fact["ahead"] = options_.jobs_ahead(job);
    tell(member(&job, "id"), std::move(fact), &local_pr_id);
}

void LocalPrReporter::running(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    const Json* existing_report = member(&pull_request, "reviewReport");
    Json report = existing_report == nullptr ? Json(Json::value_t::discarded) : *existing_report;
    const std::string at = now();
    Json start = Json::object();
    start["id"] = "review-start";
    start["kind"] = "review";
    start["label"] = "Review started";
    start["status"] = "running";
    start["at"] = at;
    start["content"] = "Review worker started.";
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    report = update_review_report(ptr(report), &start, &options);
    for (const Json& stage : planned_review_stages(job)) {
        const std::string name = js::to_string(&stage);
        Json entry = Json::object();
        entry["id"] = "stage:" + name;
        entry["kind"] = "check";
        entry["label"] = name + " check";
        entry["status"] = "queued";
        entry["at"] = at;
        entry["content"] = "Check queued.";
        report = update_review_report(ptr(report), &entry, nullptr);
    }
    const Json* reused = member(request, "reusedStages");
    if (!js::nullish(reused)) {
        if (!reused->is_array()) js::throw_type_error("job.request.reusedStages is not iterable");
        for (const Json& stage : *reused) {
            const std::string name = js::to_string(&stage);
            Json entry = Json::object();
            entry["id"] = "stage:" + name + ":result";
            entry["kind"] = "check";
            entry["label"] = name + " check";
            entry["status"] = "skipped";
            entry["at"] = at;
            entry["content"] = "Reused from an equivalent completed review stage.";
            report = update_review_report(ptr(report), &entry, nullptr);
        }
    }
    Json patch = Json::object();
    patch["checkStatus"] = "running";
    if (options_.basis) patch["reviewBasis"] = options_.basis(job, member(&pull_request, "reviewBasis"));
    put(patch, "reviewReport", ptr(report));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "ended"}, {"step", "queue"}}, &id);
    tell_step(job, "begun", "workspace");
}

void LocalPrReporter::review_stage_started(const Json& checkpoint) {
    const Json* stage = member(&checkpoint, "stage");
    if (!is_review_stage(stage)) throw js::ThrownError("Error", "Unknown review stage '" + js::to_string(stage) + "'.");
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || !js::strict_equals(member(&pull_request, "jobId"), member(&checkpoint, "jobId"))
        || !same_head(member(&pull_request, "headSha"), member(&checkpoint, "headSha")))
        return;
    Json entry = Json::object();
    entry["id"] = "stage:" + js::to_string(stage) + ":start";
    entry["kind"] = "check";
    entry["label"] = js::to_string(stage) + " check";
    entry["status"] = "running";
    entry["at"] = js::nullish(member(&checkpoint, "at")) ? Json(now()) : *member(&checkpoint, "at");
    entry["content"] = "Check started.";
    Json options = Json::object();
    put(options, "attemptId", member(&checkpoint, "jobId"));
    put(options, "headSha", member(&checkpoint, "headSha"));
    Json patch = Json::object();
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::review_ci_started(const Json& checkpoint) { record_ci_progress(checkpoint, "start"); }
void LocalPrReporter::review_ci_result(const Json& checkpoint) { record_ci_progress(checkpoint, "result"); }

void LocalPrReporter::record_ci_progress(const Json& checkpoint, const char* phase) {
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || !js::strict_equals(member(&pull_request, "jobId"), member(&checkpoint, "jobId"))
        || !same_head(member(&pull_request, "headSha"), member(&checkpoint, "headSha")))
        return;
    const Json* check = member(&checkpoint, "check");
    const Json* name_value = member(check, "name");
    const std::string name = js::nullish(name_value) ? "registered-check" : js::to_string(name_value);
    const bool is_start = std::string(phase) == "start";
    Json entry = Json::object();
    entry["id"] = "ci:" + name + ":" + phase;
    entry["kind"] = "check";
    entry["label"] = name;
    const Json* status = member(check, "status");
    entry["status"] = is_start ? std::string("running") : js::nullish(status) ? std::string("unknown") : js::to_string(status);
    entry["at"] = js::nullish(member(&checkpoint, "at")) ? Json(now()) : *member(&checkpoint, "at");
    if (is_start) entry["content"] = "Registered check started.";
    else put(entry, "content", check);
    Json options = Json::object();
    put(options, "attemptId", member(&checkpoint, "jobId"));
    put(options, "headSha", member(&checkpoint, "headSha"));
    Json patch = Json::object();
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::review_stage_completed(const Json& checkpoint) {
    const Json* stage = member(&checkpoint, "stage");
    if (!is_review_stage(stage)) throw js::ThrownError("Error", "Unknown review stage '" + js::to_string(stage) + "'.");
    const Json id = value_or(member(&checkpoint, "localPrId"), Json());
    const Json* job_id = member(&checkpoint, "jobId");
    const Json* head_sha = member(&checkpoint, "headSha");
    const Json pull_request = store_.get_pull_request(id);
    if (!js::truthy(&pull_request) || (!js::nullish(job_id) && !js::strict_equals(member(&pull_request, "jobId"), job_id))
        || !same_head(member(&pull_request, "headSha"), head_sha))
        return;
    Json payload = js::spread_copy(checkpoint);
    for (const char* key : {"localPrId", "jobId", "stage", "headSha"}) js::erase_key(payload, key);
    const Json detail = review_report_entry(stage, &payload);
    Json patch = stage_outcome_projection(stage, &payload);
    const Json progress = stage_progress_record(&pull_request);
    if (js::equals(stage, "security") && !security_stage_completed(member(&payload, "security"))) {
        patch["reviewStages"] = progress;
    } else {
        const Json at = now();
        patch["reviewStages"] = with_completed_stage(ptr(progress), stage, head_sha, &at);
    }
    Json entry = Json::object();
    entry["id"] = "stage:" + js::to_string(stage) + ":result";
    js::spread_into(entry, detail);
    entry["status"] = checkpoint_status(stage, &payload);
    entry["at"] = now();
    Json options = Json::object();
    const Json* current_job = member(&pull_request, "jobId");
    if (!js::nullish(current_job)) options["attemptId"] = *current_job;
    else if (!js::nullish(job_id)) options["attemptId"] = *job_id;
    else options["attemptId"] = "legacy:" + js::to_string(head_sha);
    put(options, "headSha", head_sha);
    patch["reviewReport"] = update_review_report(member(&pull_request, "reviewReport"), &entry, &options);
    store_.update_pull_request(id, patch);
}

void LocalPrReporter::narrative_reconciled(const Json& local_pr_id, const Json& narrative) {
    const Json pull_request = store_.get_pull_request(local_pr_id);
    if (!js::truthy(&pull_request)) return;
    const Json* head_sha = member(&narrative, "headSha");
    const Json* title = member(&narrative, "title");
    const Json* body = member(&narrative, "body");
    if (!js::is_string(head_sha) || !js::is_string(body) || body->get<std::string>().empty()) return;
    const bool title_string = js::is_string(title);
    if (!((title != nullptr && title->is_null()) || (title_string && !title->get<std::string>().empty()))) return;
    if (!same_head(member(&pull_request, "headSha"), head_sha)) return;
    Json patch = Json::object();
    if (title_string) patch["title"] = *title;
    patch["body"] = *body;
    Json record = Json::object();
    record["headSha"] = *head_sha;
    record["adjustedTitle"] = title_string;
    record["at"] = now();
    patch["narrative"] = record;
    store_.update_pull_request(local_pr_id, patch);
    if (store_.append_pull_request_event) {
        Json event = Json::object();
        event["event"] = "narrative";
        event["message"] = title_string
            ? "タイトルを内容に合わせて更新し、解説を追加しました (旧: " + js::to_string(member(&pull_request, "title")) + ")"
            : std::string("本文に解説を追加しました");
        event["tone"] = "idle";
        store_.append_pull_request_event(local_pr_id, event);
    }
}

void LocalPrReporter::completed(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json* result = member(&job, "result");
    const Json id = value_or(member(request, "localPrId"), Json());
    const bool passed = js::equals(member(result, "conclusion"), "success");
    const Json pull_request = store_.get_pull_request(id);
    const Json not_failed = false;
    Json patch = logic::completed_risk_cycle(&pull_request, &job, &not_failed);
    const Json* reviewed_head = js::coalesce(member(result, "reviewedHeadSha"), member(request, "headSha"));
    patch["checkStatus"] = passed ? "test_ok" : "action_required";
    put(patch, "reviewedHeadSha", reviewed_head);
    patch["reviewer"] = value_or(member(result, "reviewer"), nullptr);
    const Json at = now();
    patch["reviewStages"] = stage_progress_from_result(result, reviewed_head, &at);
    patch["reusedStages"] = value_or(member(result, "reusedStages"), value_or(member(request, "reusedStages"), Json::array()));
    patch["ci"] = value_or(member(result, "ci"), Json::array());
    patch["anatomia"] = analysis_projection(result);
    patch["anatomiaGate"] = anatomia_gate_projection(result);
    patch["leakage"] = value_or(member(result, "leakage"), nullptr);
    patch["security"] = value_or(member(result, "security"), nullptr);
    patch["reasons"] = value_or(member(result, "reasons"), Json::array());
    patch["advisories"] = value_or(member(result, "advisories"), Json::array());
    patch["humanQuestion"] = value_or(member(result, "humanQuestion"), nullptr);
    patch["reviewPlan"] = value_or(member(result, "plan"), nullptr);
    patch["reviewerOutput"] = value_or(member(result, "reviewerOutput"), nullptr);
    patch["antipatterns"] = value_or(member(result, "antipatterns"), nullptr);
    patch["mergeRisk"] = value_or(member(result, "mergeRisk"), nullptr);
    patch["runtimeVerification"] = value_or(member(result, "runtimeVerification"), nullptr);
    patch["geniusGuidance"] = value_or(member(result, "geniusGuidance"), nullptr);
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(result, nullptr));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the review reached its terminal result.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    const Json* gate = member(result, "anatomiaGate");
    if (js::truthy(gate) && store_.append_pull_request_event) {
        Json event = Json::object();
        event["event"] = "anatomia_gate";
        put(event, "message", member(gate, "message"));
        event["tone"] = anatomia_gate_tone(member(gate, "status"));
        store_.append_pull_request_event(id, event);
    }
    tell(member(&job, "id"),
         {{"type", "verdict"}, {"checkStatus", patch["checkStatus"]}, {"reasons", array_items(&patch["reasons"]).size()}}, &id);
    announce_review_status(passed ? "review_passed" : "review_failed", id);
    continue_after(job, id, passed);
    tell(member(&job, "id"), {{"type", "closed"}}, &id);
    announce(id);
}

void LocalPrReporter::failed(const Json& job) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    const Json failed_flag = true;
    Json patch = logic::completed_risk_cycle(&pull_request, &job, &failed_flag);
    const Json* error = member(&job, "error");
    const Json message = js::truthy(error) ? *error : Json("The local review worker failed.");
    patch["checkStatus"] = "failed";
    patch["error"] = message;
    const Json null_result = nullptr;
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(&null_result, &message));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the review worker failed.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "failed"}}, &id);
    announce_review_status("review_failed", id);
    const Json* risk = member(request, "riskReassessment");
    if (risk != nullptr && risk->is_boolean() && risk->get<bool>()) continue_after(job, id, false);
    announce(id);
}

void LocalPrReporter::conflicted(const Json& job, const std::string& reason) {
    if (!is_current(job)) {
        superseded(value_or(member(&job, "id"), nullptr));
        return;
    }
    const Json* request = member(&job, "request");
    const Json id = value_or(member(request, "localPrId"), Json());
    const Json pull_request = store_.get_pull_request(id);
    Json result = Json::object();
    result["conclusion"] = "action_required";
    result["reasons"] = Json::array({reason});
    Json patch = Json::object();
    patch["checkStatus"] = "action_required";
    patch["reasons"] = result["reasons"];
    Json final_entry = Json::object();
    final_entry["id"] = "final";
    js::spread_into(final_entry, final_review_report_entry(&result, nullptr));
    final_entry["at"] = now();
    const Json options = attempt_options(member(&job, "id"), member(request, "headSha"));
    const Json updated = update_review_report(member(&pull_request, "reviewReport"), &final_entry, &options);
    const Json finished = finish_unrun_stages(ptr(updated), job, "Not run because the head conflicts with its base.", now());
    put(patch, "reviewReport", ptr(finished));
    store_.update_pull_request(id, patch);
    tell(member(&job, "id"), {{"type", "verdict"}, {"checkStatus", patch["checkStatus"]}, {"reasons", 1}}, &id);
    tell(member(&job, "id"), {{"type", "closed"}}, &id);
    announce_review_status("review_failed", id);
    announce(id);
}

} // namespace revisor::worker
