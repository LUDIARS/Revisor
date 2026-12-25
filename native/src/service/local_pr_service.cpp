// Domain: local-pr-lifecycle
#include "service/local_pr_service.hpp"

#include "cli/file_lock.hpp"
#include "cli/git.hpp"
#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/human_decision.hpp"
#include "logic/local_contracts.hpp"
#include "logic/merge_risk.hpp"
#include "logic/pr_disposition.hpp"
#include "logic/risk_reassessment.hpp"
#include "merge/checkout_sync.hpp"
#include "merge/merge_errors.hpp"
#include "merge/release_publisher.hpp"
#include "worker/merge_repository.hpp"
#include "worker/review_checkout.hpp"
#include "worker/review_flow.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"

#include <algorithm>
#include <concepts>
#include <filesystem>
#include <set>
#include <vector>

namespace revisor::service {
namespace {

constexpr int kStaleRequeueLimit = 2;

[[noreturn]] void fail(const std::string& message, const char* code = "") {
    throw js::ThrownError("Error", message, code);
}

Json undefined() { return Json(Json::value_t::discarded); }

const Json& json_true() {
    static const Json value = true;
    return value;
}

bool missing(const Json& value) { return value.is_discarded() || value.is_null(); }

const Json* get(const Json& object, std::string_view key) { return js::get(&object, key); }

std::string text(const Json* value) { return js::to_string(value); }

/** Sets `key` when the source has it (a present null stays null, an absent value stays absent). */
void put(Json& target, const char* key, const Json* value) {
    if (value != nullptr && !value->is_discarded()) target[key] = *value;
}

/** `value ?? fallback`. */
Json coalesce(const Json* value, Json fallback) {
    return js::nullish(value) || value->is_discarded() ? std::move(fallback) : *value;
}

std::string normalize_review_lane(const Json* value) { return js::equals(value, "fast") ? "fast" : "standard"; }

/** String#trimEnd. */
std::string trim_end(const std::string& utf8) {
    std::size_t end = 0;
    std::size_t index = 0;
    while (index < utf8.size()) {
        const auto lead = static_cast<unsigned char>(utf8[index]);
        std::size_t length = 1;
        char32_t cp = lead;
        if (lead >= 0xF0) length = 4, cp = lead & 0x07;
        else if (lead >= 0xE0) length = 3, cp = lead & 0x0F;
        else if (lead >= 0xC0) length = 2, cp = lead & 0x1F;
        for (std::size_t k = 1; k < length && index + k < utf8.size(); ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(utf8[index + k]) & 0x3F);
        }
        index += length;
        if (!js::is_js_space(cp)) end = std::min(index, utf8.size());
    }
    return utf8.substr(0, end);
}

std::string error_message(const std::exception& error) { return error.what(); }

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

/** comparablePath: realpath, forward slashes, no trailing slash, lower case. */
std::string comparable_path(const std::string& path) {
    std::error_code code;
    const auto real = std::filesystem::canonical(lapilli::fs::from_utf8(path), code);
    if (code) fail("ENOENT: no such file or directory, realpath '" + path + "'");
    std::string text = lapilli::fs::to_utf8(real);
    std::replace(text.begin(), text.end(), '\\', '/');
    while (!text.empty() && text.back() == '/') text.pop_back();
    return js::to_lower_case(text);
}

Json array_of(std::initializer_list<Json> values) {
    Json array = Json::array();
    for (const Json& value : values) array.push_back(value);
    return array;
}

bool in_flight(const Json& pull_request) {
    return js::equals(get(pull_request, "checkStatus"), "queued") || js::equals(get(pull_request, "checkStatus"), "running");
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

Json append_source_links(const Json& body, const Json* source_links) {
    if (!js::is_array(source_links) || source_links->empty()) return body;
    std::string section = "関連メッセージ:";
    for (const Json& link : *source_links) {
        std::string label;
        for (const char ch : text(get(link, "label"))) {
            if (ch == '\\' || ch == '[' || ch == ']') label += '\\';
            label += ch;
        }
        section += "\n- [" + label + "](<" + text(get(link, "url")) + ">)";
    }
    if (js::truthy(&body)) return trim_end(text(&body)) + "\n\n" + section;
    return section;
}

LocalPrService::LocalPrService(LocalPrServiceOptions options) : options_(std::move(options)) {
    if (options_.store == nullptr || !options_.queue.submit) {
        js::throw_type_error("Local PR service requires a state store and review queue.");
    }
    if (!options_.activity) options_.activity = std::make_shared<MergeActivity>();
    if (!options_.now) options_.now = js::iso_now;
    if (!options_.write_stderr) options_.write_stderr = [](const std::string&) {};
    if (!options_.store->path().empty()) lifecycle_lock_path_ = options_.store->path() + ".lifecycle";
}

std::string LocalPrService::now() { return options_.now(); }

void LocalPrService::log(const std::string& event, const Json& detail, const std::string& level) {
    if (options_.log) options_.log(event, detail, level);
}

worker::ReporterStore LocalPrService::reporter_store() {
    store::LocalPrStore& state = *options_.store;
    worker::ReporterStore store;
    store.get_pull_request = [&state](const Json& id) { return state.get_pull_request(id); };
    store.update_pull_request = [&state](const Json& id, const Json& patch) {
        state.update_pull_request(id, patch.is_discarded() ? std::nullopt : std::optional<Json>(patch));
    };
    store.update_pull_request_with = [&state](const Json& id, const std::function<Json(const Json&)>& create) {
        return state.update_pull_request_with(id, [&create](Json current) -> std::optional<Json> {
            Json patch = create(current);
            if (patch.is_discarded()) return std::nullopt;
            return patch;
        });
    };
    store.append_pull_request_event = [&state](const Json& id, const Json& event) {
        state.append_pull_request_event(id, event);
    };
    store.path = state.path();
    return store;
}

// ---- repositories ----

Json LocalPrService::register_repository(const Json& registration) {
    const std::string root_path = text(get(registration, "rootPath"));
    std::error_code code;
    if (!std::filesystem::exists(lapilli::fs::from_utf8(root_path), code)) {
        fail("ENOENT: no such file or directory, access '" + root_path + "'");
    }
    const std::string top_level = cli::git(root_path, {"rev-parse", "--show-toplevel"});
    if (comparable_path(top_level) != comparable_path(root_path)) {
        fail("root_path must be the root of a Git working tree.", failure_code::invalid_argument);
    }
    cli::git(root_path, {"rev-parse", "--verify", "refs/heads/" + text(get(registration, "baseRef"))});
    options_.prepare_version_file(root_path);
    const GuardOptions guard{root_path, options_.cli_path, options_.store->path()};
    const std::string hook_path = options_.guard_needs_install(guard)
        ? options_.install_guard(guard)
        : cli::git(root_path, {"rev-parse", "--git-path", "hooks/pre-push"});
    Json record = js::spread_copy(registration);
    record["hookPath"] = hook_path;
    return options_.store->register_repository(record);
}

Json LocalPrService::update_repository_notify(const Json& repository, const Json& notify) {
    if (missing(options_.store->get_repository(repository))) return nullptr;
    return options_.store->update_repository_notify(repository, logic::repository_notify(&notify));
}

// ---- submission ----

Json LocalPrService::reuse_submitted_pull_request(const Json& existing, const Json& submission,
                                                  const Json& repository) {
    const auto submission_patch = [&submission](const Json& current) -> std::optional<Json> {
        if (!in_flight(current)) return std::nullopt;
        Json patch = Json::object();
        if (js::truthy(get(submission, "sessionId")) && !js::truthy(get(current, "sessionId"))) {
            patch["sessionId"] = *get(submission, "sessionId");
        }
        const Json current_links = coalesce(get(current, "sourceLinks"), Json::array());
        std::set<std::string> known;
        for (const Json& link : current_links) {
            const Json* url = get(link, "url");
            known.insert(url == nullptr ? std::string("\x01undefined") : url->dump());
        }
        Json added = Json::array();
        for (const Json& link : coalesce(get(submission, "sourceLinks"), Json::array())) {
            const Json* url = get(link, "url");
            if (known.count(url == nullptr ? std::string("\x01undefined") : url->dump()) == 0) added.push_back(link);
        }
        if (!added.empty()) {
            Json links = current_links;
            for (const Json& link : added) links.push_back(link);
            patch["sourceLinks"] = std::move(links);
            const Json* body = get(current, "body");
            patch["body"] = append_source_links(body == nullptr ? Json(undefined()) : *body, &added);
        }
        return patch;
    };
    const Json reused = options_.store->update_pull_request_with(get(existing, "id") ? *get(existing, "id") : Json(),
                                                                 [&](Json current) { return submission_patch(current); });
    const Json repaired = in_flight(reused) && !js::truthy(get(reused, "jobId"))
        ? enqueue(repository, reused, false, true, Json::object())
        : reused;
    if (js::equals(get(submission, "reviewLane"), "fast") && normalize_review_lane(get(repaired, "reviewLane")) != "fast") {
        Json promotion = Json::object();
        promotion["sessionId"] = coalesce(get(submission, "sessionId"), nullptr);
        return promote_pull_request(*get(repaired, "id"), promotion);
    }
    return repaired;
}

Json LocalPrService::submit_pull_request(const Json& submission) {
    if (js::equals(get(submission, "reviewLane"), "fast")) assert_fast_lane_available();
    const Json repository = options_.store->get_repository(coalesce(get(submission, "repository"), undefined()));
    if (missing(repository)) fail("Repository '" + text(get(submission, "repository")) + "' is not registered.", failure_code::repository_not_found);
    const Json base_ref = coalesce(get(submission, "baseRef"), coalesce(get(repository, "baseRef"), undefined()));
    if (!js::strict_equals(&base_ref, get(repository, "baseRef"))) {
        fail("Local PR base_ref must match the registered base '" + text(get(repository, "baseRef")) + "'.", failure_code::base_mismatch);
    }
    const std::string root_path = text(get(repository, "rootPath"));
    const Json refs = worker::inspect_local_pull_request(root_path, text(get(submission, "headRef")), text(&base_ref));
    merge::assert_local_version_unchanged(root_path, text(get(refs, "baseSha")), text(get(refs, "headSha")));
    const Json existing = options_.store->find_exact_pull_request(*get(repository, "repository"), *get(refs, "headSha"));
    if (!missing(existing)) return reuse_submitted_pull_request(existing, submission, repository);
    const Json merged = options_.store->find_merged_pull_request_by_head(*get(repository, "repository"), *get(refs, "headSha"));
    if (!missing(merged)) return merged;

    Json candidate = Json::object();
    put(candidate, "repository", get(repository, "repository"));
    put(candidate, "title", get(submission, "title"));
    const Json* body = get(submission, "body");
    const Json appended = append_source_links(body == nullptr ? Json(undefined()) : *body, get(submission, "sourceLinks"));
    if (!appended.is_discarded()) candidate["body"] = appended;
    candidate["sourceLinks"] = coalesce(get(submission, "sourceLinks"), Json::array());
    put(candidate, "author", get(submission, "author"));
    candidate["draft"] = false;
    candidate["labels"] = coalesce(get(submission, "labels"), Json::array());
    candidate["assignees"] = coalesce(get(submission, "assignees"), Json::array());
    candidate["reviewers"] = coalesce(get(submission, "reviewers"), Json::array());
    put(candidate, "headRef", get(submission, "headRef"));
    candidate["baseRef"] = base_ref;
    put(candidate, "headSha", get(refs, "headSha"));
    put(candidate, "baseSha", get(refs, "baseSha"));
    candidate["sessionId"] = coalesce(get(submission, "sessionId"), nullptr);
    candidate["reviewLane"] = normalize_review_lane(get(submission, "reviewLane"));
    const store::PersistOutcome creation = options_.store->create_pull_request_if_absent(candidate);
    if (!creation.created) return reuse_submitted_pull_request(creation.pull_request, submission, repository);
    const Json& pull_request = creation.pull_request;
    announce_lifecycle("created", pull_request);
    if (options_.defer_preparation) {
        Json first_review = Json::object();
        first_review["probeConflict"] = true;
        return enqueue(repository, pull_request, false, true, first_review);
    }
    const Json probe = probe_base_mergeability(repository, pull_request);
    if (js::equals(get(probe, "status"), "conflict")) {
        Json patch = Json::object();
        patch["checkStatus"] = "action_required";
        patch["reasons"] = array_of({coalesce(get(probe, "reason"), nullptr)});
        return options_.store->update_pull_request(*get(pull_request, "id"), patch);
    }
    return enqueue(repository, pull_request, false, true, Json::object());
}

Json LocalPrService::probe_base_mergeability(const Json& repository, const Json& pull_request) const {
    if (!options_.probe_mergeability) return nullptr;
    try {
        const Json merge_repository = options_.prepare_merge(repository, pull_request, options_.store->path());
        return options_.probe_mergeability(merge_repository, coalesce(get(pull_request, "baseRef"), undefined()),
                                           coalesce(get(pull_request, "headSha"), undefined()));
    } catch (const std::exception&) {
        return nullptr;
    }
}

// ---- re-review ----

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

// ---- merging ----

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

void LocalPrService::announce_lifecycle(const std::string& event, const Json& pull_request) {
    const Json event_name = event;
    Json record = Json::object();
    record["event"] = event;
    record["message"] = worker::pull_request_lifecycle_message(&event_name, &pull_request);
    record["tone"] = worker::pull_request_lifecycle_tone(&event_name);
    options_.store->append_pull_request_event(*get(pull_request, "id"), record);
    if (!options_.notify_lifecycle) return;
    try {
        options_.notify_lifecycle(event, pull_request);
    } catch (const std::exception&) {
        // Discord status is observability only; it must not change PR admission.
    }
}

Json LocalPrService::merge_pull_request(const Json& id, const Json& options) {
    const Json* human = get(options, "humanApproved");
    const bool human_approved = human == nullptr || human->is_discarded() ? true : js::truthy(human);
    const Json bypass = coalesce(get(options, "bypass"), nullptr);
    const bool defer_push = js::truthy(get(options, "deferPush"));
    const Json bypass_reason = coalesce(get(bypass, "reason"), "");
    if (js::truthy(&bypass) && js::trim(text(&bypass_reason)).empty()) {
        fail("A bypass merge requires a reason.", failure_code::invalid_argument);
    }
    const auto once = [&]() -> Json {
        if (!lifecycle_lock_path_) return merge_once(id, human_approved, bypass, defer_push);
        Json result;
        cli::with_file_lock(*lifecycle_lock_path_, [&] { result = merge_once(id, human_approved, bypass, defer_push); },
                            "merge-pull-request");
        return result;
    };
    if (options_.publication_coordinator == nullptr) return once();
    return options_.publication_coordinator->run(once);
}

Json LocalPrService::merge_once(const Json& id, bool human_approved, const Json& bypass, bool defer_push) {
    const Json pull_request = options_.store->get_pull_request(id);
    if (missing(pull_request)) fail("Local PR '" + text(&id) + "' was not found.", failure_code::local_pr_not_found);
    if (!js::equals(get(pull_request, "status"), "open")) {
        fail("Only an open local PR can be merged (it is '" + text(get(pull_request, "status")) + "').",
             js::equals(get(pull_request, "status"), "merged") ? failure_code::pr_already_merged : failure_code::pr_not_open);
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
        call.defer_push = defer_push;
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
        announce_lifecycle(is_bypass ? "bypass_merged" : "merged", settled);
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
