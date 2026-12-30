// Domain: pr-notification
// The best-effort notices a review and a merge send out (stage 5e): the Discord and Slack
// webhooks (src/discord-webhook.mjs, src/slack-webhook.mjs), the Concordia session inject and
// shared chat (notifyConcordia / notifyConcordiaChat of src/concordia-context.mjs), the repository's
// own notification targets (src/repository-notification.mjs), the lifecycle notice delivery
// (src/pr-lifecycle-notice.mjs), the review completion notice and its delivery record
// (src/review-completion-notice.mjs, src/review-failure-detail.mjs,
// src/completion-notice-delivery.mjs).
//
// A notice never changes a verdict: every sender answers false when the request fails.
#pragma once

#include "cli/context.hpp"
#include "worker/local_reporter.hpp"
#include "worker/review_flow.hpp"

#include "lapilli/json.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/**
 * fetch(url, { method: "POST", headers: { "Content-Type": "application/json" }, body, signal })
 * reduced to what the notices read: the status (response.ok), or nullopt when the request failed.
 */
using NoticePost = std::function<std::optional<int>(const std::string& url, const std::string& body,
                                                    std::chrono::milliseconds timeout)>;
/** POST through default_http_transport(). */
NoticePost default_notice_post();

// ---- src/discord-webhook.mjs / src/slack-webhook.mjs ----

/** truncateContent(text, max = 2000), in UTF-16 units. */
std::string truncate_content(const std::string& text, std::size_t max = 2000);
/** postDiscordWebhook({ url, text, username }). */
bool post_discord_webhook(const Json* url, const Json* text, const std::string& username, const NoticePost& post);
/** sanitizeSlackText(value). */
std::string sanitize_slack_text(const Json* value);
/** postSlackWebhook({ url, text }). */
bool post_slack_webhook(const Json* url, const Json* text, const NoticePost& post);

// ---- src/concordia-context.mjs ----

/** notifyConcordia({ baseUrl, sessionId, text }): POST /v1/sessions/<id>/inject. */
bool notify_concordia(const Json* base_url, const Json* session_id, const Json* text, const NoticePost& post);
/** notifyConcordiaChat({ baseUrl, sessionId, channel = "報告", authorLabel = "Revisor", text }): POST /v1/chat. */
bool notify_concordia_chat(const Json* base_url, const Json* session_id, const Json* channel, const Json* author_label,
                           const Json* text, const NoticePost& post);

// ---- src/pr-lifecycle-notice.mjs ----

/** notifyPullRequestLifecycle: to the submitting session's 報告 channel through Concordia chat. */
bool notify_pull_request_lifecycle(const Json* event, const Json* pull_request, const Json* base_url,
                                   const NoticePost& post);
/** notifyPullRequestLifecycleWebhook: straight to Revisor's own Discord webhook. */
bool notify_pull_request_lifecycle_webhook(const Json* event, const Json* pull_request, const Json* url,
                                           const NoticePost& post);

// ---- src/repository-notification.mjs ----

struct RepositoryNotifyDeps {
    cli::Env env = cli::Env::current();
    std::string cwd;
    /** optionalWebhookSecret(name, env). */
    std::function<std::optional<std::string>(const std::string& name)> read_secret;
    /** optionalConcordiaUrl(cwd, true). */
    std::function<std::optional<std::string>()> resolve_concordia_url;
    NoticePost post;
};
RepositoryNotifyDeps default_repository_notify_deps(const cli::Env& env, const std::string& cwd);

/** deliverRepositoryNotifications({ targets, text, release }): [{ target, sent }]. */
Json deliver_repository_notifications(const Json* targets, const Json* text, const Json& release,
                                      const RepositoryNotifyDeps& deps);
/**
 * notifyRepositoryEvent({ repository, event, text, kind, tag, previousTag, version, title, notice,
 * releaseUrl, publishedAt }); `input` holds those fields.
 */
Json notify_repository_event(const Json& input, const RepositoryNotifyDeps& deps);

// ---- src/review-failure-detail.mjs ----

/** outputTail(output): { text, cut } or null. */
Json output_tail(const Json* output);
std::vector<std::string> failed_check_lines(const Json* ci);
std::vector<std::string> review_error_lines(const Json* error);
std::vector<std::string> failure_next_step_lines(bool has_failed_checks);

// ---- src/review-completion-notice.mjs ----

std::string review_completion_message(const Json& pull_request);
/** notifyReviewCompletion({ pullRequest, baseUrl, notify: notifyConcordia }). */
bool notify_review_completion(const Json* pull_request, const Json* base_url, const NoticePost& post);

// ---- src/completion-notice-delivery.mjs ----

/** The sha256 of the review attempt and its terminal state (noticeKey). */
std::string completion_notice_key(const Json& pull_request);

/**
 * deliverCompletionNotice({ store, pullRequest, send, now }): claims the notice on the record before
 * any I/O, sends once, records accepted / unconfirmed and a timeline event.
 */
bool deliver_completion_notice(const ReporterStore& store, const Json& pull_request,
                               const std::function<bool(const Json& pull_request)>& send, const Clock& now,
                               const std::function<std::string()>& new_attempt);

} // namespace revisor::worker
