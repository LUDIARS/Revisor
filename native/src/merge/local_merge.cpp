// Domain: remote-publication
#include "merge/local_merge.hpp"

#include "cli/config_store.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/leakage.hpp"
#include "merge/base_relanding.hpp"
#include "merge/merge_errors.hpp"
#include "merge/publication_records.hpp"
#include "worker/process.hpp"
#include "worker/review_tools.hpp"
#include "worker/review_checkout.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <iostream>

namespace revisor::merge {

namespace {

constexpr std::size_t kMaxRefusalReasons = 5;
constexpr std::size_t kMaxRefusalReasonLength = 300;
constexpr std::size_t kMaxRefusalStateLength = 100;

[[noreturn]] void fail(const std::string& message, const char* code) { throw js::ThrownError("Error", message, code); }

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string text_of(const Json& object, const char* key) { return js::to_string(js::get(&object, key)); }

/** String(value) of a field that may be undefined ("undefined") or null ("null"). */
std::string string_field(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return value == nullptr ? std::string("undefined") : js::to_string(value);
}

/** Copies a field unless it is undefined. */
void put(Json& out, const char* key, const Json* value) {
    if (value != nullptr) out[key] = *value;
}

std::string slice_units(const std::string& text, std::size_t maximum) {
    const std::wstring units = js::to_units(text);
    if (units.size() <= maximum) return text;
    return js::from_units(std::wstring_view(units).substr(0, maximum));
}

std::string merge_refusal_text(const Json* value, std::size_t maximum) {
    static const js::JsRegex kSpaces("\\s+", "g");
    const std::string raw = js::nullish(value) ? std::string() : js::to_string(value);
    const std::string flattened =
        js::replace(kSpaces, logic::redact_secret_lines(raw), [](const js::RegexMatch&) { return std::string(" "); });
    return slice_units(js::trim(flattened), maximum);
}

[[noreturn]] void throw_merge_state_refusal(const Json& pull_request) {
    std::vector<std::string> safe;
    if (const Json* reasons = js::get(&pull_request, "reasons"); reasons != nullptr && reasons->is_array()) {
        for (const Json& reason : *reasons) {
            if (!reason.is_string()) continue;
            std::string text = merge_refusal_text(&reason, kMaxRefusalReasonLength);
            if (!text.empty()) safe.push_back(std::move(text));
        }
    }
    const std::size_t shown = std::min(safe.size(), kMaxRefusalReasons);
    const std::size_t omitted = safe.size() - shown;
    std::string status = merge_refusal_text(js::get(&pull_request, "status"), kMaxRefusalStateLength);
    if (status.empty()) status = "unknown";
    std::string check = merge_refusal_text(js::get(&pull_request, "checkStatus"), kMaxRefusalStateLength);
    if (check.empty()) check = "unknown";
    std::string because;
    if (shown > 0) {
        because = " Recorded reasons: ";
        for (std::size_t k = 0; k < shown; ++k) because += (k ? " / " : "") + safe[k];
        if (omitted > 0) because += " / " + std::to_string(omitted) + " more";
    }
    fail("Only an Open / Test OK local PR can be squash merged (status='" + status + "', checkStatus='" + check + "')."
         + because,
         js::equals(js::get(&pull_request, "status"), "open") ? failure_code::gate_not_passed : failure_code::pr_not_open);
}

std::vector<std::string> commit_message(const Json& pull_request) {
    const std::string body = js::trim(text_of(pull_request, "body"));
    std::vector<std::string> args = {text_of(pull_request, "title")};
    if (!body.empty()) {
        args.emplace_back("-m");
        args.push_back(body);
    }
    args.emplace_back("-m");
    args.push_back("Revisor-Local-PR: " + text_of(pull_request, "id"));
    return args;
}

/** The number of findings below the limit. */
Json assert_merge_security_scan(const std::string& worktree_path, const std::string& base_sha, const cli::Env& env,
                                const MergeScan& scan, bool allow_system_failure_override) {
    Json security = scan(worktree_path, base_sha, env);
    if (security.is_null()) security = Json::object();
    const Json* status = js::get(&security, "status");
    if (js::equals(status, "findings")) {
        const Json* reason = js::get(&security, "reason");
        fail("Merge blocked: " + string_field(security, "totalFindings") + " security finding(s) at or above '"
             + string_field(security, "failOnSeverity") + "'"
             + (js::truthy(reason) ? " (" + js::to_string(reason) + ")" : std::string())
             + ". Fix them and submit a new review.",
             failure_code::security_blocked);
    }
    if (js::equals(status, "error")) {
        if (allow_system_failure_override) return 0;
        fail("Merge blocked: the pre-merge security scan did not complete (" + string_field(security, "reason") + ").",
             failure_code::scan_failed);
    }
    if (!js::equals(status, "passed") && !js::equals(status, "skipped")) {
        if (allow_system_failure_override) return 0;
        fail("Merge blocked: the pre-merge security scan produced no usable result.", failure_code::scan_failed);
    }
    const Json* findings = js::get(&security, "totalFindings");
    return findings != nullptr && findings->is_number() ? *findings : Json(0);
}

std::optional<std::string> optional_sha(const Json* value) {
    if (value == nullptr || !value->is_string()) return std::nullopt;
    return value->get<std::string>();
}

void assert_reviewed_content_unchanged(const std::string& root, const Json* reviewed, const std::string& head_sha,
                                       const std::string& base_sha) {
    bool unchanged = false;
    try {
        const Json reviewed_sha = reviewed == nullptr ? Json() : *reviewed;
        const std::string reviewed_patch = worker::diff_patch_id(root, reviewed_sha, base_sha);
        const std::string current_patch = worker::diff_patch_id(root, head_sha, base_sha);
        unchanged = reviewed_patch == current_patch;
    } catch (const std::exception&) {
        throw StaleReviewError(
            "The reviewed head is gone and the current head cannot be compared to it; a new review is required.",
            head_sha);
    }
    if (!unchanged) throw StaleReviewError("The head content changed after the review; a new review is required.", head_sha);
}

bool local_base_contains_prepared_merge(const std::string& root, const std::string& base_sha,
                                        const std::string& merge_commit_sha) {
    try {
        return lower(worker::git(root, {"merge-base", base_sha, merge_commit_sha})) == lower(merge_commit_sha);
    } catch (const std::exception&) {
        return false;
    }
}

bool has_staged_changes(const std::string& worktree_path) {
    return !js::trim(worker::git(worktree_path, {"diff", "--cached", "--name-only"})).empty();
}

void assert_reviewed_content_already_landed(const std::string& root, const Json* reviewed, const std::string& base_sha) {
    try {
        worker::assert_safe_sha(reviewed == nullptr ? Json() : *reviewed, "reviewed head sha");
        worker::assert_safe_sha(base_sha, "base sha");
        const std::string cherry = worker::git(root, {"cherry", base_sha, reviewed->get<std::string>()});
        bool unlanded = false;
        for (const std::string& line : js::split_lines(cherry)) unlanded = unlanded || line.rfind('+', 0) == 0;
        if (!unlanded) return;
    } catch (const std::exception&) {
        throw StaleReviewError("The reviewed head cannot be verified against the current base; a new review is required.",
                               optional_sha(reviewed));
    }
    throw StaleReviewError(
        "Re-landing the current head on the current base produces no change, but git cherry does not find every "
        "reviewed patch on the base. The base may already carry the same effect by another route (a regenerated "
        "lockfile, a squash), or the current head may have discarded reviewed work. Compare the reviewed head with the "
        "current base before re-submitting.",
        optional_sha(reviewed));
}

void record_deferred_publication(const std::string& root, const Json& local_pr_id, const std::string& merge_commit_sha,
                                 const Json& publication, const std::function<void(const std::string&)>& log) {
    if (!is_deferred_publication(&publication)) return;
    remember_pending_publish(root, local_pr_id, merge_commit_sha);
    log("GitHub publish を保留しました (" + string_field(publication, "deferredReason")
        + ") — ローカルのマージは完了しています。 後で 'revisor publish-pending' を実行してください。");
}

Json release_tag_of(const Json& publication) {
    const Json* tag = js::get(&publication, "releaseTag");
    return js::nullish(tag) ? Json() : *tag;
}

/** The request with every default filled in. */
struct Resolved {
    const SquashMergeRequest& request;
    std::function<void(const std::string&)> log;
    MergeEventLog log_event;
    ReadPublishedBase read_published_base;
};

Resolved resolve(const SquashMergeRequest& request) {
    Resolved resolved{request, request.log, request.log_event, request.read_published_base};
    if (!resolved.log) resolved.log = [](const std::string& message) { std::cerr << "Revisor: " << message << "\n"; };
    if (!resolved.log_event) resolved.log_event = service_merge_log(request.env, std::cerr);
    if (!resolved.read_published_base) {
        resolved.read_published_base = default_read_published_base(request.create_client, request.remote_git);
    }
    return resolved;
}

Json publish_with(const Resolved& resolved, const std::string& expected_base_sha, const std::string& merge_commit_sha,
                  const std::optional<std::string>& prepared_tag) {
    const SquashMergeRequest& request = resolved.request;
    PublishRequest publish;
    publish.repository = request.repository;
    publish.pull_request = request.pull_request;
    publish.expected_base_sha = expected_base_sha;
    publish.merge_commit_sha = merge_commit_sha;
    publish.prepared_tag = prepared_tag;
    publish.defer_push = request.defer_push;
    publish.env = request.env;
    publish.create_client = request.create_client;
    publish.remote_git = request.remote_git;
    publish.plain_push = request.plain_push;
    return request.publish(publish);
}

/** What the failed publication of `merge_commit_sha` left on the hosting service. */
PublishEffect read_back_publication(const Resolved& resolved, const std::string& expected_base_sha, const std::string& merge_commit_sha) {
    try {
        const Json published = resolved.read_published_base(resolved.request.repository, text_of(resolved.request.pull_request, "baseRef"),
                                                            resolved.request.env);
        if (!published.is_string()) return PublishEffect::Unknown;
        const std::string sha = lower(published.get<std::string>());
        if (sha == lower(merge_commit_sha)) return PublishEffect::Committed;
        return sha == lower(expected_base_sha) ? PublishEffect::None : PublishEffect::Unknown;
    } catch (const std::exception&) {
        return PublishEffect::Unknown;
    }
}

void passed(const Resolved& resolved, MergeStep step, std::initializer_list<std::pair<const char*, Json>> members) {
    if (resolved.request.progress == nullptr) return;
    Json result = Json::object();
    for (const auto& [key, value] : members)
        if (!js::nullish(&value)) result[key] = value;
    resolved.request.progress->passed(step, result);
}

/**
 * publish_with, for a merge somebody follows: a connection that breaks during the push does not tell whether the
 * commit arrived. When the hosting service has it, the rest of the publication (tag, release) is done now.
 */
Json publish_followed(const Resolved& resolved, const std::string& expected_base_sha, const std::string& merge_commit_sha,
                      const std::optional<std::string>& prepared_tag) {
    MergeProgress* progress = resolved.request.progress;
    if (progress == nullptr) return publish_with(resolved, expected_base_sha, merge_commit_sha, prepared_tag);
    Json publication;
    const auto publish = [&] {
        publication = publish_with(resolved, expected_base_sha, merge_commit_sha, prepared_tag);
        passed(resolved, MergeStep::Publish,
               {{"mergeCommitSha", merge_commit_sha}, {"publication", is_deferred_publication(&publication) ? "deferred" : "published"},
                {"tag", release_tag_of(publication)}});
    };
    try {
        publish();
    } catch (const BaseMovedError&) {
        progress->publish_failed(PublishEffect::None);
        throw;
    } catch (const std::exception&) {
        const PublishEffect effect = read_back_publication(resolved, expected_base_sha, merge_commit_sha);
        progress->publish_failed(effect);
        if (effect != PublishEffect::Committed) throw;
        publish();
    }
    return publication;
}

Json attempt_squash_merge(const Resolved& resolved) {
    const SquashMergeRequest& request = resolved.request;
    const Json& repository = request.repository;
    const Json& pr = request.pull_request;
    const std::string root = text_of(repository, "rootPath");
    const bool bypass = js::truthy(&request.bypass);
    Json subject = Json::object();
    put(subject, "repository", js::get(&repository, "repository"));
    put(subject, "localPrId", js::get(&pr, "id"));
    put(subject, "number", js::get(&pr, "number"));
    put(subject, "headRef", js::get(&pr, "headRef"));
    put(subject, "baseRef", js::get(&pr, "baseRef"));
    const auto with = [&](std::initializer_list<std::pair<const char*, Json>> extra) {
        Json detail = subject;
        for (const auto& [key, value] : extra) detail[key] = value;
        return detail;
    };
    if (!js::equals(js::get(&pr, "status"), "open") || (!bypass && !js::equals(js::get(&pr, "checkStatus"), "test_ok"))) {
        Json detail = subject;
        put(detail, "status", js::get(&pr, "status"));
        put(detail, "checkStatus", js::get(&pr, "checkStatus"));
        resolved.log_event("merge_refused", detail, "warn");
        throw_merge_state_refusal(pr);
    }
    try {
        logic::assert_commit_message_free_of_confidential_terms(
            js::nullish(js::get(&repository, "repository")) ? Json() : repository["repository"],
            js::get(&pr, "title") ? pr["title"] : Json(), js::get(&pr, "body") ? pr["body"] : Json(),
            [&] {
                Json env = Json::object();
                for (const auto& [name, value] : request.env.list()) env[name] = value;
                return env;
            }());
    } catch (...) {
        resolved.log_event("merge_refused_confidential_terms", subject, "warn");
        throw;
    }
    const std::string base_ref = text_of(pr, "baseRef");
    const std::string head_ref = text_of(pr, "headRef");
    const std::string base_sha = worker::git(root, {"rev-parse", "--verify", "refs/heads/" + base_ref});
    const std::string head_sha = worker::git(root, {"rev-parse", "--verify", "refs/heads/" + head_ref});
    const Json* reviewed = js::get(&pr, "reviewedHeadSha");
    {
        Json detail = with({{"baseSha", base_sha}, {"headSha", head_sha}});
        put(detail, "reviewedHeadSha", reviewed);
        resolved.log_event("merge_attempt_started", detail, "info");
    }
    assert_local_version_unchanged_against_registered_base(repository, base_ref, head_ref);
    if (allows_merge_index_lock_recovery(request.auto_merge, request.bypass, request.allow_system_failure_override, pr,
                                         head_sha)) {
        worker::IndexLockRecovery recovery;
        recovery.env = request.env.list();
        recovery.windows = request.windows;
        recovery.execute = request.index_lock_execute;
        if (!recovery.execute) {
            recovery.execute = [](const std::string& command, const std::vector<std::string>& args,
                                  const std::string& cwd, const std::vector<std::pair<std::string, std::string>>& env) {
                worker::ProcessRequest process;
                process.command = command;
                process.args = args;
                process.cwd = cwd;
                process.env = env;
                process.timeout = std::chrono::milliseconds(120'000);
                const worker::ProcessResult result = worker::run_process(process);
                Json out = Json::object();
                out["ok"] = result.ok;
                out["stdout"] = result.stdout_text;
                out["stderr"] = result.stderr_text;
                return out;
            };
        }
        worker::recover_merge_index_lock(repository, recovery);
    }
    passed(resolved, MergeStep::Prepare, {{"baseSha", base_sha}});
    const std::string reviewed_text = reviewed == nullptr ? std::string("undefined") : js::to_string(reviewed);
    if (!bypass && lower(head_sha) != lower(reviewed_text)) {
        resolved.log_event("merge_head_moved_since_review", with({{"baseSha", base_sha}, {"headSha", head_sha}}), "info");
    }
    const Json local_pr_id = js::get(&pr, "id") ? pr["id"] : Json();
    const Json prepared = find_prepared_merge(root, local_pr_id);
    if (!prepared.is_null()) {
        const std::string prepared_sha = prepared["mergeCommitSha"].get<std::string>();
        const Json decision =
            classify_prepared_merge(repository, pr, prepared, base_sha, request.env, resolved.read_published_base);
        if (js::truthy(js::get(&decision, "notice"))) resolved.log(decision["notice"].get<std::string>());
        if (js::equals(js::get(&decision, "action"), "reuse")) {
            const std::string expected_base_sha = worker::git(root, {"rev-parse", prepared_sha + "^"});
            const Json tag = prepared["tag"];
            resolved.log_event("merge_prepared_reused", with({{"mergeCommitSha", prepared_sha}, {"tag", tag}}), "info");
            passed(resolved, MergeStep::Reland, {{"preparedSha", prepared_sha}, {"reused", true}});
            passed(resolved, MergeStep::Security, {{"findings", 0}, {"reused", true}});
            const Json publication = publish_followed(
                resolved, expected_base_sha, prepared_sha,
                tag.is_string() ? std::optional<std::string>(tag.get<std::string>()) : std::nullopt);
            record_deferred_publication(root, local_pr_id, prepared_sha, publication, resolved.log);
            if (!local_base_contains_prepared_merge(root, base_sha, prepared_sha)) {
                worker::advance_local_branch(root, base_ref, base_sha, prepared_sha);
            }
            forget_prepared_merge(root, local_pr_id, prepared_sha);
            resolved.log_event("merge_completed",
                               with({{"baseSha", base_sha}, {"mergeCommitSha", prepared_sha},
                                     {"releaseTag", release_tag_of(publication)}}),
                               "info");
            return publication;
        }
        forget_prepared_merge(root, local_pr_id, prepared_sha);
    }
    worker::Worktrees worktrees;
    worktrees.root = worker::make_scratch_dir("revisor-squash-merge-", cli::config::read_settings(request.env));
    worktrees.head = node_path::join({worktrees.root, "integration"});
    worktrees.base = node_path::join({worktrees.root, "unused"});
    try {
        try {
            reland_head_on_base(root, worktrees.head, base_sha, head_sha, base_ref,
                                worker::review_checkout_mode(repository));
        } catch (const MergeConflictError& error) {
            const Json divergence = worker::read_base_divergence(repository, base_ref, worker::default_merge_git());
            Json detail = with({{"baseSha", base_sha}, {"headSha", head_sha}, {"conflictFiles", error.conflicted_paths()},
                                {"gitMessage", error.what()}});
            if (js::truthy(&divergence)) detail["baseDivergence"] = divergence;
            resolved.log_event("merge_conflict_detected", detail, "warn");
            if (js::truthy(js::get(&divergence, "diverged"))) {
                throw MergeConflictError(
                    std::string(error.what()) + " Note: Revisor's merge repository has '" + base_ref + "' at "
                        + js::to_string(js::get(&divergence, "mergeBaseSha"))
                        + ", on a different line of history from the registered checkout's "
                        + js::to_string(js::get(&divergence, "registeredBaseSha"))
                        + ". Rebasing the submitted branch cannot clear this; the merge base has to be reconciled first.",
                    error.conflicted_paths());
            }
            throw;
        }
        if (!has_staged_changes(worktrees.head)) {
            if (!bypass) assert_reviewed_content_already_landed(root, reviewed, base_sha);
            resolved.log("Local PR " + text_of(pr, "id") + ": no remaining diff after re-landing on " + base_ref + ".");
            worker::cleanup_worktrees(root, worktrees);
            // The base has it all: nothing to scan or to send.
            passed(resolved, MergeStep::Reland, {{"preparedSha", base_sha}, {"reused", true}});
            passed(resolved, MergeStep::Security, {{"findings", 0}, {"reused", true}});
            passed(resolved, MergeStep::Publish, {{"mergeCommitSha", base_sha}, {"publication", "published"}});
            return base_sha;
        }
        if (!bypass && lower(head_sha) != lower(reviewed_text)) {
            assert_reviewed_content_unchanged(root, reviewed, head_sha, base_sha);
        }
        std::vector<std::string> commit = {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost",
                                           "commit", "-m"};
        for (std::string& part : commit_message(pr)) commit.push_back(std::move(part));
        worker::git_without_lfs(worktrees.head, commit);
        const std::string merge_commit_sha = worker::git(worktrees.head, {"rev-parse", "HEAD"});
        resolved.log_event("merge_squash_committed", with({{"baseSha", base_sha}, {"mergeCommitSha", merge_commit_sha}}),
                           "info");
        passed(resolved, MergeStep::Reland, {{"preparedSha", merge_commit_sha}, {"reused", false}});
        const Json findings = assert_merge_security_scan(worktrees.head, base_sha, request.env, request.scan,
                                                         request.allow_system_failure_override || bypass);
        passed(resolved, MergeStep::Security, {{"findings", findings}, {"reused", false}});
        remember_prepared_merge(root, local_pr_id, merge_commit_sha);
        const Json publication = publish_followed(resolved, base_sha, merge_commit_sha, std::nullopt);
        record_deferred_publication(root, local_pr_id, merge_commit_sha, publication, resolved.log);
        worker::advance_local_branch(root, base_ref, base_sha, merge_commit_sha);
        forget_prepared_merge(root, local_pr_id, merge_commit_sha);
        resolved.log_event("merge_completed",
                           with({{"baseSha", base_sha}, {"mergeCommitSha", merge_commit_sha},
                                 {"releaseTag", release_tag_of(publication)}}),
                           "info");
        worker::cleanup_worktrees(root, worktrees);
        return publication;
    } catch (...) {
        worker::cleanup_worktrees(root, worktrees);
        throw;
    }
}

} // namespace

bool allows_merge_index_lock_recovery(bool auto_merge, const Json& bypass, bool allow_system_failure_override,
                                      const Json& pull_request, const std::string& head_sha) {
    const Json* reviewed = js::get(&pull_request, "reviewedHeadSha");
    return auto_merge && !js::truthy(&bypass) && !allow_system_failure_override
           && js::equals(js::get(&pull_request, "status"), "open")
           && js::equals(js::get(&pull_request, "checkStatus"), "test_ok") && reviewed != nullptr && reviewed->is_string()
           && lower(reviewed->get<std::string>()) == lower(head_sha);
}

MergeScan default_merge_scan() {
    return [](const std::string& worktree_path, const std::string& diff_base, const cli::Env& env) {
        return worker::run_security_scan(worktree_path, diff_base, cli::config::read_settings(env));
    };
}

Json squash_merge_local_pull_request(const SquashMergeRequest& request) {
    const Resolved resolved = resolve(request);
    try {
        return attempt_squash_merge(resolved);
    } catch (const BaseMovedError& error) {
        const Json& pr = request.pull_request;
        Json detail = Json::object();
        put(detail, "repository", js::get(&request.repository, "repository"));
        put(detail, "localPrId", js::get(&pr, "id"));
        put(detail, "number", js::get(&pr, "number"));
        put(detail, "baseRef", js::get(&pr, "baseRef"));
        detail["reason"] = error.what();
        resolved.log_event("merge_base_reconcile_started", detail, "warn");
        const std::string root = text_of(request.repository, "rootPath");
        const Json local_pr_id = js::get(&pr, "id") ? pr["id"] : Json();
        const Json prepared = find_prepared_merge(root, local_pr_id);
        if (!prepared.is_null()) {
            const std::string prepared_sha = prepared["mergeCommitSha"].get<std::string>();
            forget_prepared_merge(root, local_pr_id, prepared_sha);
            if (js::truthy(&prepared["tag"])) {
                forget_prepared_release_tag(root, prepared["tag"].get<std::string>(), prepared_sha);
            }
        }
        if (request.reconcile_base) {
            request.reconcile_base(request.repository, text_of(pr, "baseRef"), request.env);
        } else {
            ReconcileOptions options;
            options.env = request.env;
            options.create_client = request.create_client;
            options.remote_git = request.remote_git;
            reconcile_base_with_remote(request.repository, text_of(pr, "baseRef"), options);
        }
        return attempt_squash_merge(resolved);
    }
}

} // namespace revisor::merge
