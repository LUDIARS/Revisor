// Domain: local-pr-lifecycle
#include "service/local_pr_service.hpp"

#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/risk_reassessment.hpp"
#include "merge/release_publisher.hpp"
#include "service/local_pr_values.hpp"
#include "worker/merge_repository.hpp"
#include "worker/review_checkout.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <set>
#include <vector>

namespace revisor::service {

using namespace detail;

namespace {

/** reviewRequest(repository, reviewRepository, pullRequest, options). */
Json review_request(const Json& repository, const Json& review_repository, const Json& pull_request,
                    const Json& options) {
    Json request = Json::object();
    put(request, "localPrId", get(pull_request, "id"));
    put(request, "repository", get(repository, "repository"));
    put(request, "number", get(pull_request, "number"));
    put(request, "headSha", get(pull_request, "headSha"));
    put(request, "headRef", get(pull_request, "headRef"));
    put(request, "headRepository", get(repository, "repository"));
    put(request, "baseRef", get(pull_request, "baseRef"));
    put(request, "baseSha", get(pull_request, "baseSha"));
    put(request, "rootPath", get(repository, "rootPath"));
    put(request, "reviewRootPath", get(review_repository, "rootPath"));
    put(request, "testCases", get(repository, "testCases"));
    put(request, "augurBlockTimeoutMs", get(repository, "augurBlockTimeoutMs"));
    request["reviewCheckout"] = worker::review_checkout_mode(repository);
    const bool reassessment = js::strict_equals(get(options, "riskReassessment"), &json_true());
    request["riskReassessment"] = reassessment;
    if (reassessment) {
        const Json* record = get(pull_request, "riskReassessment");
        Json context = Json::object();
        put(context, "score", js::get(record, "initialScore"));
        context["factors"] = coalesce(js::get(record, "factors"), Json::array());
        context["reasons"] = coalesce(js::get(record, "reasons"), Json::array());
        request["riskReassessmentContext"] = std::move(context);
    }
    request["reviewMode"] = coalesce(get(options, "reviewMode"), "full");
    request["verificationTargets"] = coalesce(get(options, "verificationTargets"), Json::array());
    request["reusedStages"] = coalesce(get(options, "reusedStages"), Json::array());
    request["previousReview"] = coalesce(get(options, "previousReview"), nullptr);
    Json body = Json::object();
    put(body, "title", get(pull_request, "title"));
    put(body, "body", get(pull_request, "body"));
    body["narrative"] = coalesce(get(pull_request, "narrative"), nullptr);
    request["pullRequest"] = std::move(body);
    request["reviewedContentUnchanged"] = js::strict_equals(get(options, "reviewedContentUnchanged"), &json_true());
    request["reviewLane"] = normalize_review_lane(get(pull_request, "reviewLane"));
    return request;
}

std::vector<std::string> validation_mode_skips(const Json& settings) {
    std::vector<std::string> skips;
    if (js::truthy(get(settings, "costValidationSkipReview"))) skips.emplace_back("reviewer_autofix");
    if (js::truthy(get(settings, "costValidationSkipGenius"))) skips.emplace_back("genius_judgment");
    if (js::truthy(get(settings, "costValidationSkipAnatomiaDomain"))) skips.emplace_back("anatomia_domain_review");
    std::sort(skips.begin(), skips.end());
    return skips;
}

} // namespace

Json LocalPrService::retry_pull_request(const Json& id, const Json& options) {
    const Json pull_request = options_.store->get_pull_request(id);
    if (missing(pull_request)) fail("Local PR '" + text(&id) + "' was not found.", failure_code::local_pr_not_found);
    if (!js::equals(get(pull_request, "status"), "open")) fail("Only an open local PR can be reviewed again.", failure_code::pr_not_open);
    const Json* fast_lane = get(options, "fastLane");
    const Json* force = get(options, "force");
    if (fast_lane != nullptr && !fast_lane->is_boolean()) fail("fast_lane must be a boolean.", failure_code::invalid_argument);
    if (force != nullptr && !force->is_boolean()) fail("force must be a boolean.", failure_code::invalid_argument);
    const bool fast = fast_lane != nullptr && fast_lane->get<bool>();
    const bool forced = force != nullptr && force->get<bool>();
    if (fast) assert_fast_lane_available();
    if (forced) abandon_stalled_review(pull_request);
    RequeueOptions requeue_options;
    requeue_options.review_lane = fast ? "fast" : "standard";
    requeue_options.allow_active_same_head = forced;
    requeue_options.notice_session_id = coalesce(get(options, "noticeSessionId"), nullptr);
    requeue_options.reason = restart_reason::manual;
    return requeue(pull_request, requeue_options);
}

Json LocalPrService::promote_pull_request(const Json& id, const Json& options) {
    const Json pull_request = options_.store->get_pull_request(id);
    if (missing(pull_request)) fail("Local PR '" + text(&id) + "' was not found.", failure_code::local_pr_not_found);
    if (!js::equals(get(pull_request, "status"), "open") || !js::equals(get(pull_request, "checkStatus"), "queued")) {
        fail("Only a queued open local PR can be moved to the fast lane.", failure_code::not_queued);
    }
    const Json session_id = coalesce(get(options, "sessionId"), nullptr);
    if (js::truthy(&session_id) && js::truthy(get(pull_request, "sessionId"))
        && !js::strict_equals(&session_id, get(pull_request, "sessionId"))) {
        fail("Only the submitting Concordia session can promote this local PR.", failure_code::forbidden);
    }
    if (normalize_review_lane(get(pull_request, "reviewLane")) == "fast") return pull_request;
    assert_fast_lane_available();
    options_.queue.promote(id);
    Json patch = Json::object();
    patch["reviewLane"] = "fast";
    patch["fastLanePromotedAt"] = now();
    patch["fastLaneRequestedBySessionId"] = session_id;
    return options_.store->update_pull_request(id, patch);
}

Json LocalPrService::close_pull_request(const Json& id, const Json& options) {
    const Json* reason = get(options, "reason");
    const std::string close_reason = reason != nullptr && reason->is_string() ? js::trim(reason->get<std::string>()) : "";
    if (close_reason.empty()) {
        fail("Closing a local PR requires a reason (it is what makes the withdrawal reviewable).", failure_code::invalid_argument);
    }
    {
        const std::lock_guard<std::mutex> guard(options_.activity->mutex);
        if (options_.activity->merging.count(text(&id)) > 0) {
            fail("A local PR being merged cannot be closed; wait for the merge to finish.", failure_code::merge_in_progress);
        }
    }
    const auto assert_closable = [&] {
        const Json pull_request = options_.store->get_pull_request(id);
        if (missing(pull_request)) fail("Local PR '" + text(&id) + "' was not found.", failure_code::local_pr_not_found);
        if (!js::equals(get(pull_request, "status"), "open")) {
            fail("Only an open local PR can be closed (it is '" + text(get(pull_request, "status")) + "').", failure_code::pr_not_open);
        }
        if (in_flight(pull_request)) fail("A local PR under review cannot be closed; wait for the review to finish.", failure_code::review_in_progress);
    };
    // Refused before the lifecycle lock, which another PR's merge may hold for minutes; checked again under it.
    assert_closable();
    const auto close = [&]() -> Json {
        assert_closable();
        Json patch = Json::object();
        patch["status"] = "closed";
        patch["closedAt"] = now();
        patch["closeReason"] = close_reason;
        return options_.store->update_pull_request(id, patch);
    };
    Json closed;
    if (lifecycle_lock_path_) {
        cli::with_file_lock(*lifecycle_lock_path_, [&] { closed = close(); }, "close-pull-request");
    } else {
        closed = close();
    }
    announce_lifecycle("closed", closed);
    return closed;
}

Json LocalPrService::recover_interrupted_reviews() {
    std::vector<Json> interrupted;
    for (const Json& pull_request : options_.store->list_pull_requests()) {
        if (js::equals(get(pull_request, "status"), "open") && in_flight(pull_request)
            && !has_active_review_job(*get(pull_request, "id"), false)) {
            interrupted.push_back(pull_request);
        }
    }
    Json recovered = Json::array();
    Json failed = Json::array();
    for (const Json& candidate : interrupted) {
        const Json read = options_.store->get_pull_request(*get(candidate, "id"));
        const Json pull_request = missing(read) ? candidate : read;
        const auto entry = [&pull_request]() {
            Json value = Json::object();
            put(value, "id", get(pull_request, "id"));
            put(value, "repository", get(pull_request, "repository"));
            put(value, "number", get(pull_request, "number"));
            return value;
        };
        try {
            RequeueOptions requeue_options;
            requeue_options.announce_failure = false;
            requeue_options.allow_active_same_head = true;
            requeue_options.reason = restart_reason::interrupted;
            requeue(pull_request, requeue_options);
            recovered.push_back(entry());
        } catch (const std::exception& error) {
            const std::string reason = error_message(error);
            Json patch = Json::object();
            patch["checkStatus"] = "failed";
            patch["error"] = "Revisor restarted while this review was in flight and it could not be resumed: " + reason;
            const Json record = options_.store->update_pull_request(*get(pull_request, "id"), patch);
            announce_lifecycle("review_failed", record);
            Json value = entry();
            value["reason"] = reason;
            failed.push_back(std::move(value));
        }
    }
    Json summary = Json::object();
    summary["scanned"] = interrupted.size();
    summary["recovered"] = std::move(recovered);
    summary["failed"] = std::move(failed);
    return summary;
}

bool LocalPrService::reviewed_content_unchanged(const Json& repository, const Json& pull_request, const Json& refs) {
    const Json reviewed = worker::reviewed_head_sha_of(&pull_request);
    if (!reviewed.is_string() || reviewed.get<std::string>().empty()) return false;
    if (js::to_lower_case(reviewed.get<std::string>()) == js::to_lower_case(text(get(refs, "headSha")))) return true;
    try {
        const std::string root_path = text(get(repository, "rootPath"));
        const Json base_sha = coalesce(get(refs, "baseSha"), undefined());
        const std::string reviewed_patch = worker::diff_patch_id(root_path, reviewed, base_sha);
        const std::string current_patch = worker::diff_patch_id(root_path, coalesce(get(refs, "headSha"), undefined()), base_sha);
        return !reviewed_patch.empty() && reviewed_patch == current_patch;
    } catch (const std::exception&) {
        return false;
    }
}

bool LocalPrService::admit_stale_requeue(const Json& id, const Json& head_sha) {
    const std::string key = js::truthy(&head_sha) ? js::to_lower_case(text(&head_sha)) : "unknown";
    const Json record = options_.store->get_pull_request(id);
    const Json* previous = missing(record) ? nullptr : get(record, "staleReviewRequeue");
    const double count = js::truthy(previous) && js::equals(js::get(previous, "headSha"), key)
        ? js::to_number(js::get(previous, "count"))
        : 0;
    if (count >= kStaleRequeueLimit) return false;
    Json requeue_record = Json::object();
    requeue_record["headSha"] = key;
    requeue_record["count"] = js::number(count + 1);
    Json patch = Json::object();
    patch["staleReviewRequeue"] = std::move(requeue_record);
    options_.store->update_pull_request(id, patch);
    return true;
}

Json LocalPrService::requeue(const Json& pull_request, RequeueOptions options) {
    const std::string reason = options.reason.value_or(
        options.force_full_review ? restart_reason::risk_reassessment : restart_reason::stale_content);
    const std::string review_lane = options.review_lane.value_or(normalize_review_lane(get(pull_request, "reviewLane")));
    const Json repository = options_.store->get_repository(coalesce(get(pull_request, "repository"), undefined()));
    if (missing(repository)) fail("Repository '" + text(get(pull_request, "repository")) + "' is not registered.", failure_code::repository_not_found);
    const std::string root_path = text(get(repository, "rootPath"));
    const Json refs = worker::inspect_local_pull_request(root_path, text(get(pull_request, "headRef")),
                                                         text(get(pull_request, "baseRef")));
    const Json& id = *get(pull_request, "id");
    if (!options.allow_active_same_head && in_flight(pull_request)
        && js::strict_equals(get(refs, "headSha"), get(pull_request, "headSha")) && has_active_review_job(id)) {
        fail("A local PR under review cannot be re-queued at the same head; wait for it to finish.", failure_code::review_in_progress);
    }
    merge::assert_local_version_unchanged(root_path, text(get(refs, "baseSha")), text(get(refs, "headSha")));
    const bool content_unchanged = reviewed_content_unchanged(repository, pull_request, refs);
    Json scope_options = Json::object();
    scope_options["reviewedContentUnchanged"] = content_unchanged;
    Json scope = worker::retry_review_scope(&pull_request, get(refs, "headSha"), &scope_options);

    const Json* review_plan = get(pull_request, "reviewPlan");
    std::vector<std::string> previous_mode;
    if (const Json* skipped = js::get(js::get(review_plan, "validationMode"), "skipped"); js::is_array(skipped)) {
        for (const Json& value : *skipped) previous_mode.push_back(js::to_string(&value));
    }
    std::sort(previous_mode.begin(), previous_mode.end());
    const std::vector<std::string> current_mode = js::truthy(review_plan)
        ? validation_mode_skips(options_.load_settings())
        : std::vector<std::string>{};
    if (js::truthy(review_plan) && previous_mode != current_mode) {
        scope = Json::object();
        scope["reviewMode"] = "full";
        scope["verificationTargets"] = Json::array();
    }
    if (options.force_full_review) {
        scope = Json::object();
        scope["reviewMode"] = "full";
        scope["verificationTargets"] = Json::array();
        scope["riskReassessment"] = true;
    }
    const Json previous_review = js::equals(get(scope, "reviewMode"), "verification")
        ? merge::previous_review_snapshot(&pull_request)
        : Json(nullptr);
    const Json reused_stages = coalesce(get(scope, "reusedStages"), Json::array());

    Json patch = worker::pending_review_projection();
    if (js::truthy(&options.notice_session_id)) patch["noticeSessionId"] = options.notice_session_id;
    js::spread_into(patch, worker::retained_stage_projection(&pull_request, &reused_stages));
    patch["reviewStages"] = worker::retained_stage_progress(&pull_request, &reused_stages, get(refs, "headSha"));
    patch["reusedStages"] = reused_stages;
    put(patch, "headSha", get(refs, "headSha"));
    put(patch, "baseSha", get(refs, "baseSha"));
    patch["checkStatus"] = "queued";
    patch["error"] = nullptr;
    patch["mergeError"] = nullptr;
    patch["reviewLane"] = review_lane == "fast" ? "fast" : "standard";
    if (reason == restart_reason::manual) js::spread_into(patch, logic::reset_risk_cycle_projection());
    const Json updated = options_.store->update_pull_request(id, patch);

    Json request_options = js::spread_copy(scope);
    request_options["previousReview"] = previous_review;
    request_options["reviewedContentUnchanged"] = content_unchanged;
    const Json requeued = enqueue(repository, updated, true, options.announce_failure, request_options);
    announce_stage_reuse(pull_request, reused_stages, scope);
    announce_review_restart(requeued, reason);
    return requeued;
}

void LocalPrService::announce_review_restart(const Json& pull_request, const std::string& reason) {
    announce_lifecycle("review_queued", pull_request);
    if (!options_.notify_review_restart) return;
    try {
        options_.notify_review_restart(pull_request, reason);
    } catch (const std::exception&) {
        // Session notification is observability only; it must not change PR admission.
    }
}

void LocalPrService::announce_stage_reuse(const Json& pull_request, const Json& reused_stages, const Json& scope) {
    if (!reused_stages.is_array() || reused_stages.empty()) return;
    const Json* matched = js::get(get(scope, "reusedReview"), "matchedBy");
    std::string matched_by = "記録済み段階";
    if (js::equals(matched, "diff_content")) matched_by = "差分の内容一致";
    else if (js::equals(matched, "merge_conflict_resolution")) matched_by = "マージ衝突解消後の引き継ぎ";
    else if (js::equals(matched, "head_sha")) matched_by = "head SHA 一致";
    const Json* targets = get(scope, "verificationTargets");
    const std::string rerun = js::is_array(targets) ? js::join(*targets, ", ") : "";
    Json event = Json::object();
    event["event"] = "review_stage_reuse";
    event["message"] = "通過済みの審査段階を引き継ぎます (" + js::join(reused_stages, ", ") + "): " + matched_by
        + "。 再実行: " + (rerun.empty() ? "なし" : rerun);
    event["tone"] = "idle";
    options_.store->append_pull_request_event(*get(pull_request, "id"), event);
}

Json LocalPrService::abandon_stalled_review(const Json& pull_request) {
    if (options_.jobs == nullptr) fail("A forced retry requires the durable review job store.");
    const Json reason = "The review was force-retried while it was still marked running; Revisor abandoned the stalled job.";
    Json patch = Json::object();
    patch["jobId"] = nullptr;
    patch["checkStatus"] = "failed";
    patch["error"] = reason;
    options_.store->update_pull_request(*get(pull_request, "id"), patch);
    return abandon_jobs(pull_request, reason.get<std::string>());
}

Json LocalPrService::settle_obsolete_review_jobs(const Json& pull_request, const std::string& reason) {
    if (options_.jobs == nullptr) return Json::array();
    return abandon_jobs(pull_request, reason);
}

Json LocalPrService::abandon_jobs(const Json& pull_request, const std::string& reason) {
    const Json text_reason = reason;
    Json jobs = options_.jobs->abandon_for_local_pr(get(pull_request, "id"), &text_reason);
    if (options_.notify_abandoned) options_.notify_abandoned(jobs);
    return jobs;
}

bool LocalPrService::has_active_review_job(const Json& pull_request_id, bool unknown_is_active) {
    if (options_.jobs == nullptr) return unknown_is_active;
    for (const Json& job : options_.jobs->list()) {
        const Json* owner = js::coalesce(get(job, "localPrId"), js::get(get(job, "request"), "localPrId"));
        if (js::strict_equals(owner, &pull_request_id)
            && (js::equals(get(job, "status"), "queued") || js::equals(get(job, "status"), "running"))) {
            return true;
        }
    }
    return false;
}

Json LocalPrService::enqueue(const Json& repository, const Json& pull_request, bool force, bool announce_failure,
                             const Json& request_options) {
    try {
        if (options_.defer_preparation) {
            // The path the worker's prepare_queued_review will fill; nothing runs git here.
            const Json state_path = options_.store->path();
            Json review_repository = js::spread_copy(repository);
            review_repository["rootPath"] = worker::resolve_merge_repository_path(repository, &state_path);
            Json request = review_request(repository, review_repository, pull_request, request_options);
            Json preparation = Json::object();
            preparation["probeConflict"] = js::truthy(get(request_options, "probeConflict"));
            request["preparation"] = std::move(preparation);
            options_.queue.submit(request, force);
            return options_.store->get_pull_request(*get(pull_request, "id"));
        }
        const Json review_repository = options_.prepare_merge(repository, pull_request, options_.store->path());
        options_.refresh_review_base(review_repository, coalesce(get(pull_request, "baseRef"), undefined()));
        options_.queue.submit(review_request(repository, review_repository, pull_request, request_options), force);
    } catch (const std::exception& error) {
        Json patch = Json::object();
        patch["checkStatus"] = "failed";
        patch["error"] = error_message(error);
        const Json failed = options_.store->update_pull_request(*get(pull_request, "id"), patch);
        if (announce_failure) announce_lifecycle("review_failed", failed);
        throw;
    }
    return options_.store->get_pull_request(*get(pull_request, "id"));
}

Json LocalPrService::queued_review_source(const Json& request) {
    const Json* preparation = get(request, "preparation");
    if (preparation == nullptr || !preparation->is_object()) return nullptr;
    Json source = Json::object();
    source["repository"] = options_.store->get_repository(coalesce(get(request, "repository"), undefined()));
    source["pullRequest"] = options_.store->get_pull_request(coalesce(get(request, "localPrId"), undefined()));
    if (missing(source["repository"])) fail("Repository '" + text(get(request, "repository")) + "' is not registered.", failure_code::repository_not_found);
    if (missing(source["pullRequest"])) fail("Local PR '" + text(get(request, "localPrId")) + "' was not found.", failure_code::local_pr_not_found);
    return source;
}

QueuedReviewPreparation LocalPrService::prepare_queued_review(const Json& request, const Json& source) const {
    QueuedReviewPreparation prepared;
    if (missing(source)) return prepared;
    const Json& repository = source.at("repository");
    const Json& pull_request = source.at("pullRequest");
    if (js::truthy(js::get(get(request, "preparation"), "probeConflict"))) {
        const Json probe = probe_base_mergeability(repository, pull_request);
        if (js::equals(get(probe, "status"), "conflict")) {
            prepared.conflict = text(get(probe, "reason"));
            return prepared;
        }
    }
    const Json review_repository = options_.prepare_merge(repository, pull_request, options_.store->path());
    options_.refresh_review_base(review_repository, coalesce(get(pull_request, "baseRef"), undefined()));
    return prepared;
}

} // namespace revisor::service
