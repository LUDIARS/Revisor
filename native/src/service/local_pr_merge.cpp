// Domain: local-pr-lifecycle
#include "service/local_pr_service.hpp"

#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/human_decision.hpp"
#include "logic/merge_risk.hpp"
#include "logic/pr_disposition.hpp"
#include "merge/checkout_sync.hpp"
#include "merge/merge_errors.hpp"
#include "service/local_pr_values.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <concepts>
#include <set>
#include <vector>

namespace revisor::service {

using namespace detail;

namespace {

std::string error_name(const std::exception& error) {
    if (const auto* workspace = dynamic_cast<const worker::WorkspaceError*>(&error)) return workspace->name();
    if (const auto* thrown = dynamic_cast<const js::ThrownError*>(&error)) return thrown->name();
    return "Error";
}

merge::FailureText failure_text(const std::exception& error) {
    merge::FailureText failure;
    failure.name = error_name(error);
    failure.message = error.what();
    return failure;
}

/** A scope guard for the `finally` blocks. */
template <std::invocable Fn>
struct Finally {
    Fn run;
    ~Finally() { run(); }
};
template <std::invocable Fn>
Finally(Fn) -> Finally<Fn>;

} // namespace

Json LocalPrService::record_checkout_sync(const Json& pull_request, const Json& repository, const Json& merge_commit_sha,
                                          const Json& sync_reason) {
    Json inspection;
    try {
        inspection = options_.inspect_checkout(coalesce(get(repository, "rootPath"), undefined()),
                                               coalesce(get(pull_request, "baseRef"), undefined()), merge_commit_sha);
    } catch (const std::exception& error) {
        inspection = Json::object();
        inspection["state"] = "unknown";
        inspection["detail"] = merge::sanitize_checkout_sync_detail(error.what());
        inspection["baseSha"] = nullptr;
    }
    static const std::vector<std::string> states = {"in_sync", "worktree_dirty", "not_fast_forward", "missing_commit",
                                                    "unknown"};
    const Json* state_value = get(inspection, "state");
    const std::string state = state_value != nullptr && state_value->is_string()
            && std::find(states.begin(), states.end(), state_value->get<std::string>()) != states.end()
        ? state_value->get<std::string>()
        : "unknown";
    if (state == "in_sync") return pull_request;
    const Json* detail = get(inspection, "detail");
    Json checkout_sync = Json::object();
    checkout_sync["state"] = state;
    checkout_sync["detail"] = merge::sanitize_checkout_sync_detail(js::nullish(detail) ? "" : text(detail));
    put(checkout_sync, "baseRef", get(pull_request, "baseRef"));
    checkout_sync["baseSha"] = coalesce(get(inspection, "baseSha"), nullptr);
    checkout_sync["mergeCommitSha"] = merge_commit_sha;
    checkout_sync["syncReason"] = js::truthy(&sync_reason)
        ? Json(merge::sanitize_checkout_sync_detail(text(&sync_reason)))
        : Json(nullptr);
    checkout_sync["checkedAt"] = now();
    try {
        Json detail_log = Json::object();
        put(detail_log, "localPrId", get(pull_request, "id"));
        put(detail_log, "repository", get(pull_request, "repository"));
        put(detail_log, "number", get(pull_request, "number"));
        detail_log["state"] = state;
        put(detail_log, "baseRef", get(pull_request, "baseRef"));
        log("merge_checkout_not_synced", detail_log, "warn");
    } catch (const std::exception&) {
        // Observability only.
    }
    Json patch = Json::object();
    patch["checkoutSync"] = std::move(checkout_sync);
    return options_.store->update_pull_request(*get(pull_request, "id"), patch);
}

bool LocalPrService::announce_lifecycle(const std::string& event, const Json& pull_request) {
    const Json event_name = event;
    Json record = Json::object();
    record["event"] = event;
    record["message"] = worker::pull_request_lifecycle_message(&event_name, &pull_request);
    record["tone"] = worker::pull_request_lifecycle_tone(&event_name);
    options_.store->append_pull_request_event(*get(pull_request, "id"), record);
    if (!options_.notify_lifecycle) return true;
    try {
        options_.notify_lifecycle(event, pull_request);
        return true;
    } catch (const std::exception&) {
        // Discord status is observability only; it must not change PR admission.
        return false;
    }
}

Json LocalPrService::merge_pull_request(const Json& id, const Json& options, merge::MergeProgress* progress) {
    const Json* human = get(options, "humanApproved");
    const bool human_approved = human == nullptr || human->is_discarded() ? true : js::truthy(human);
    const Json bypass = coalesce(get(options, "bypass"), nullptr);
    const Json bypass_reason = coalesce(get(bypass, "reason"), "");
    if (js::truthy(&bypass) && js::trim(text(&bypass_reason)).empty()) {
        fail("A bypass merge requires a reason.", failure_code::invalid_argument);
    }
    const auto once = [&]() -> Json {
        if (!lifecycle_lock_path_) return merge_once(id, human_approved, bypass, options, progress);
        Json result;
        cli::with_file_lock(*lifecycle_lock_path_, [&] { result = merge_once(id, human_approved, bypass, options, progress); },
                            "merge-pull-request");
        return result;
    };
    if (options_.publication_coordinator == nullptr) return once();
    return options_.publication_coordinator->run(once);
}

Json LocalPrService::merge_once(const Json& id, bool human_approved, const Json& bypass, const Json& options, merge::MergeProgress* progress) {
    if (progress != nullptr && !progress->entered()) fail("The merge was given up while it waited for its turn.", failure_code::publication_busy);
    const Json pull_request = options_.store->get_pull_request(id);
    if (missing(pull_request)) fail("Local PR '" + text(&id) + "' was not found.", failure_code::local_pr_not_found);
    if (!js::equals(get(pull_request, "status"), "open")) {
        fail("Only an open local PR can be merged (it is '" + text(get(pull_request, "status")) + "').",
             js::equals(get(pull_request, "status"), "merged") ? failure_code::pr_already_merged : failure_code::pr_not_open);
    }
    if (progress != nullptr && !js::equals(get(pull_request, "headSha"), text(get(options, "headSha")))) {
        fail("The head of the local PR is not the one that was judged.", failure_code::head_changed);
    }
    const Json repository = options_.store->get_repository(coalesce(get(pull_request, "repository"), undefined()));
    if (missing(repository)) fail("Repository '" + text(get(pull_request, "repository")) + "' is not registered.", failure_code::repository_not_found);
    const std::string key = text(&id);
    {
        const std::lock_guard<std::mutex> guard(options_.activity->mutex);
        options_.activity->merging.insert(key);
    }
    Finally release{[this, key] {
        const std::lock_guard<std::mutex> guard(options_.activity->mutex);
        options_.activity->merging.erase(key);
    }};
    const bool is_bypass = js::truthy(&bypass);
    Json merge_root_path = nullptr;
    const auto record_failure = [&](const std::exception& error) {
        try {
            if (options_.log_merge_failure) {
                options_.log_merge_failure(failure_text(error), repository, pull_request, merge_root_path);
            }
        } catch (const std::exception&) {
            // Observability failure must not replace the merge failure.
        }
    };
    try {
        const Json approved = human_approved ? logic::approved_pull_request_for_manual_merge(&pull_request) : pull_request;
        const bool allow_override = human_approved
            && (logic::is_human_overrideable_review_hold(&pull_request)
                || logic::can_bypass_pre_merge_system_failure(&pull_request));
        const Json merge_repository = options_.prepare_merge(repository, approved, options_.store->path());
        merge_root_path = coalesce(get(merge_repository, "rootPath"), nullptr);
        MergeCall call;
        call.repository = merge_repository;
        call.pull_request = approved;
        call.allow_system_failure_override = allow_override;
        call.auto_merge = !human_approved && !is_bypass;
        call.defer_push = js::truthy(get(options, "deferPush"));
        call.progress = progress;
        call.bypass = is_bypass ? bypass : Json(undefined());
        const Json publication = options_.merge(call);
        const Json merge_commit_sha = publication.is_string()
            ? publication
            : coalesce(get(publication, "mergeCommitSha"), undefined());
        const bool deferred = merge::is_deferred_publication(&publication);
        const bool is_object = publication.is_object() || publication.is_null();
        Json patch = Json::object();
        patch["status"] = "merged";
        patch["checkStatus"] = "test_ok";
        patch["jobId"] = nullptr;
        patch["reasons"] = Json::array();
        if (!merge_commit_sha.is_discarded()) patch["mergeCommitSha"] = merge_commit_sha;
        patch["mergeError"] = nullptr;
        patch["releaseTag"] = is_object ? coalesce(get(publication, "releaseTag"), nullptr) : Json(nullptr);
        patch["releaseUrl"] = is_object ? coalesce(get(publication, "releaseUrl"), nullptr) : Json(nullptr);
        patch["publication"] = deferred ? "deferred" : "published";
        patch["deferredPublishReason"] = deferred ? coalesce(get(publication, "deferredReason"), nullptr) : Json(nullptr);
        patch["publishedAt"] = deferred ? Json(nullptr) : Json(now());
        patch["mergedAt"] = now();
        if (is_bypass) {
            Json record = Json::object();
            record["reason"] = js::trim(text(get(bypass, "reason")));
            record["actor"] = coalesce(get(bypass, "actor"), "cli");
            put(record, "checkStatusAtMerge", get(pull_request, "checkStatus"));
            record["reviewedHeadSha"] = coalesce(get(pull_request, "reviewedHeadSha"), nullptr);
            record["at"] = now();
            record["reviewedAfterRecovery"] = false;
            patch["bypassMerge"] = std::move(record);
        }
        const Json merged = options_.store->update_pull_request(id, patch);
        const auto step_done = [progress](merge::MergeStep step, bool ok, const char* member, const Json& value) {
            if (progress == nullptr) return;
            if (ok) progress->passed(step, {{member, value}});
            else progress->missed(step);
        };
        step_done(merge::MergeStep::Settle, true, "prStatus", "merged");
        try {
            settle_obsolete_review_jobs(merged, "The local PR was merged; Revisor settled the review job that was still in flight.");
        } catch (const std::exception& error) {
            try {
                Json detail = Json::object();
                put(detail, "localPrId", get(merged, "id"));
                put(detail, "repository", get(merged, "repository"));
                detail["error"] = error_message(error);
                log("review_job_settlement_failed", detail, "warn");
            } catch (const std::exception&) {
                // The merge state is already terminal.
            }
        }
        const Json sync = options_.sync_checkout(coalesce(get(repository, "rootPath"), undefined()), merge_root_path,
                                                 coalesce(get(pull_request, "baseRef"), undefined()));
        const bool synced = js::truthy(get(sync, "synced"));
        if (!synced) {
            options_.write_stderr("Revisor did not fast-forward " + text(get(repository, "repository")) + " "
                                  + text(get(pull_request, "baseRef")) + " in " + text(get(repository, "rootPath")) + ": "
                                  + text(get(sync, "reason")) + "\n");
        }
        const Json settled = record_checkout_sync(merged, repository, merge_commit_sha.is_discarded() ? Json(nullptr) : merge_commit_sha,
                                                  synced ? Json(nullptr) : coalesce(get(sync, "reason"), nullptr));
        step_done(merge::MergeStep::CheckoutSync, synced, "synced", true);
        const bool announced = announce_lifecycle(is_bypass ? "bypass_merged" : "merged", settled);
        step_done(merge::MergeStep::Announce, announced, "sent", true);
        const Json risk = logic::effective_merge_risk(&pull_request);
        const Json* score = js::get(&risk, "score");
        if (!js::nullish(score) && js::to_number(score) >= 60) {
            try {
                worker::notify_risk_once(reporter_store(), id, "merged", options_.notify_risk, options_.now);
            } catch (const std::exception&) {
                Json detail = Json::object();
                detail["localPrId"] = id;
                detail["event"] = "merged";
                log("risk_notice_unrecorded", detail, "warn");
            }
        }
        return settled;
    } catch (const merge::MergeConflictError& error) {
        record_failure(error);
        const Json reviewed_head_sha = worker::reviewed_head_sha_of(&pull_request);
        Json query = Json::object();
        query["headSha"] = reviewed_head_sha;
        const Json completed = worker::completed_stages_for_head(&pull_request, &query);
        const bool review_completed = std::any_of(completed.begin(), completed.end(),
                                                  [](const Json& stage) { return js::equals(&stage, "review"); });
        Json patch = Json::object();
        patch["checkStatus"] = "action_required";
        patch["reasons"] = array_of({error.what()});
        if (review_completed && js::truthy(&reviewed_head_sha)) {
            Json record = Json::object();
            record["reviewedHeadSha"] = reviewed_head_sha;
            Json paths = Json::array();
            for (const std::string& path : error.conflicted_paths()) paths.push_back(path);
            record["conflictedPaths"] = std::move(paths);
            record["at"] = now();
            patch["mergeConflictAfterReview"] = std::move(record);
        }
        const Json returned = options_.store->update_pull_request(id, patch);
        if (options_.notify_returned) options_.notify_returned(returned);
        throw;
    } catch (const merge::StaleReviewError& error) {
        record_failure(error);
        const Json head_sha = error.head_sha() ? Json(*error.head_sha()) : coalesce(get(pull_request, "headSha"), undefined());
        if (!admit_stale_requeue(id, head_sha)) {
            Json patch = Json::object();
            patch["checkStatus"] = "action_required";
            patch["reasons"] = array_of({std::string(error.what()) + " 同じヘッドで再審査を "
                                         + std::to_string(kStaleRequeueLimit) + " 回試しても解消しないため、"
                                         + "自動再審査を停止しました。"});
            const Json held = options_.store->update_pull_request(id, patch);
            announce_lifecycle("review_failed", held);
            throw;
        }
        requeue(pull_request, RequeueOptions{});
        throw;
    } catch (const std::exception& error) {
        record_failure(error);
        Json patch = Json::object();
        patch["mergeError"] = merge::merge_failure_message(failure_text(error));
        options_.store->update_pull_request(id, patch);
        throw;
    }
}

Json LocalPrService::sweep_auto_merge() {
    Json summary = Json::object();
    summary["attempted"] = 0;
    summary["merged"] = 0;
    summary["failed"] = 0;
    {
        const std::lock_guard<std::mutex> guard(options_.activity->mutex);
        if (options_.activity->sweeping) return summary;
        options_.activity->sweeping = true;
    }
    Finally release{[this] {
        const std::lock_guard<std::mutex> guard(options_.activity->mutex);
        options_.activity->sweeping = false;
    }};
    int attempted = 0;
    int merged_count = 0;
    int failed_count = 0;
    const auto finish = [&] {
        summary["attempted"] = attempted;
        summary["merged"] = merged_count;
        summary["failed"] = failed_count;
        return summary;
    };
    const Json settings = options_.load_settings();
    if (!js::truthy(get(settings, "autoMergeEnabled"))) return finish();
    std::vector<Json> candidates;
    for (const Json& pull_request : options_.store->list_pull_requests()) {
        if (js::equals(get(pull_request, "status"), "open") && js::equals(get(pull_request, "checkStatus"), "test_ok")) {
            candidates.push_back(pull_request);
        }
    }
    const Json enabled = true;
    for (const Json& candidate : candidates) {
        const Json pull_request = options_.store->get_pull_request(*get(candidate, "id"));
        if (missing(pull_request) || !js::equals(get(pull_request, "status"), "open")
            || !js::equals(get(pull_request, "checkStatus"), "test_ok")) {
            continue;
        }
        const Json& id = *get(pull_request, "id");
        const auto force_requeue = [this](const Json& reserved) {
            RequeueOptions requeue_options;
            requeue_options.force_full_review = true;
            requeue(reserved, requeue_options);
        };
        if (worker::handle_risk_reassessment(reporter_store(), id, &enabled, force_requeue, options_.notify_risk,
                                             options_.now)) {
            continue;
        }
        const Json decision = logic::auto_merge_decision(options_.store->get_pull_request(id), &settings);
        if (!js::truthy(get(decision, "merge"))) {
            Json detail = Json::object();
            put(detail, "repository", get(pull_request, "repository"));
            detail["localPrId"] = id;
            put(detail, "number", get(pull_request, "number"));
            put(detail, "reason", get(decision, "reason"));
            log("auto_merge_skipped", detail);
            continue;
        }
        attempted += 1;
        Json merge_options = Json::object();
        merge_options["humanApproved"] = false;
        try {
            merge_pull_request(id, merge_options);
            const Json merged_flag = true;
            Json patch = Json::object();
            patch["autoMerge"] = logic::auto_merge_record(&merged_flag, get(decision, "reason"), now());
            options_.store->update_pull_request(id, patch);
            merged_count += 1;
        } catch (const std::exception& error) {
            failed_count += 1;
            if (dynamic_cast<const merge::MergeConflictError*>(&error) == nullptr
                && dynamic_cast<const merge::StaleReviewError*>(&error) == nullptr) {
                const Json merged_flag = false;
                const Json reason = "自動マージに失敗しました: " + error_message(error);
                Json patch = Json::object();
                patch["autoMerge"] = logic::auto_merge_record(&merged_flag, &reason, now());
                options_.store->update_pull_request(id, patch);
            }
        }
    }
    return finish();
}

Json LocalPrService::auto_merge_if_eligible(const Json& id) {
    const Json pull_request = options_.store->get_pull_request(id);
    if (missing(pull_request)) return nullptr;
    const Json settings = options_.load_settings();
    const auto force_requeue = [this](const Json& reserved) {
        RequeueOptions requeue_options;
        requeue_options.force_full_review = true;
        requeue(reserved, requeue_options);
    };
    if (worker::handle_risk_reassessment(reporter_store(), id, get(settings, "autoMergeEnabled"), force_requeue,
                                         options_.notify_risk, options_.now)) {
        return options_.store->get_pull_request(id);
    }
    const Json decision = logic::auto_merge_decision(options_.store->get_pull_request(id), &settings);
    if (!js::truthy(get(decision, "merge"))) {
        if (!js::truthy(get(settings, "autoMergeEnabled"))) return pull_request;
        const Json merged_flag = false;
        Json patch = Json::object();
        patch["autoMerge"] = logic::auto_merge_record(&merged_flag, get(decision, "reason"), now());
        return options_.store->update_pull_request(id, patch);
    }
    Json merge_options = Json::object();
    merge_options["humanApproved"] = false;
    try {
        merge_pull_request(id, merge_options);
        const Json merged_flag = true;
        Json patch = Json::object();
        patch["autoMerge"] = logic::auto_merge_record(&merged_flag, get(decision, "reason"), now());
        return options_.store->update_pull_request(id, patch);
    } catch (const std::exception& error) {
        if (dynamic_cast<const merge::MergeConflictError*>(&error) != nullptr
            || dynamic_cast<const merge::StaleReviewError*>(&error) != nullptr) {
            return options_.store->get_pull_request(id);
        }
        const Json merged_flag = false;
        const Json reason = "自動マージに失敗しました: " + error_message(error);
        Json patch = Json::object();
        patch["autoMerge"] = logic::auto_merge_record(&merged_flag, &reason, now());
        return options_.store->update_pull_request(id, patch);
    }
}

void LocalPrService::assert_fast_lane_available() {
    const Json settings = options_.load_settings();
    const Json* slots = get(settings, "fastLaneSlots");
    if ((js::nullish(slots) ? 0.0 : js::to_number(slots)) < 1) {
        fail("Fast lane is unavailable: configure at least 2 workers and reserve 1 or 2 fast-lane slots.", failure_code::fast_lane_unavailable);
    }
}

} // namespace revisor::service
