// Domain: pr-notification
#include "worker/notices.hpp"

#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "worker/review_tools.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/url.hpp"

#include <cmath>

namespace revisor::worker {

namespace {

constexpr std::chrono::milliseconds kNoticeTimeout{3000};
const std::string kZeroWidthSpace = "\xE2\x80\x8B";

const Json* member(const Json* object, std::string_view key) { return js::get(object, key); }

/** Put `value` under `key` unless it is undefined (JSON.stringify drops undefined members). */
void put(Json& object, const char* key, const Json* value) {
    if (value == nullptr || value->is_discarded()) return;
    object[key] = *value;
}

bool ok_status(const std::optional<int>& status) { return status && *status >= 200 && *status <= 299; }

/** baseUrl.replace(/\/$/, ""). */
std::string trim_one_slash(const Json* base_url) {
    std::string base = js::to_string(base_url);
    if (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

/** String(value).slice(-units). */
std::string tail_units(const std::string& text, std::size_t units) {
    const std::wstring wide = js::to_units(text);
    if (wide.size() <= units) return text;
    return js::from_units(std::wstring_view(wide).substr(wide.size() - units));
}

struct Clipped {
    std::string text;
    bool clipped = false;
};

Clipped clip(const std::string& text, std::size_t max) {
    if (js::utf16_length(text) <= max) return {text, false};
    return {js::slice_units(text, max), true};
}

std::vector<std::string> indent(const std::string& text, const std::string& prefix = "    ") {
    std::vector<std::string> out;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = text.find('\n', start);
        out.push_back(prefix + text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out += '\n';
        out += lines[i];
    }
    return out;
}

void append(std::vector<std::string>& lines, const std::vector<std::string>& more) {
    lines.insert(lines.end(), more.begin(), more.end());
}

/** String#trimEnd. */
std::string trim_end(const std::string& text) {
    std::u32string points;
    for (char32_t cp : js::code_points(text)) points.push_back(cp);
    std::size_t end = points.size();
    while (end > 0 && js::is_js_space(points[end - 1])) --end;
    if (end == points.size()) return text;
    // Cut the UTF-8 after the last kept code point.
    std::size_t kept = 0;
    std::size_t byte = 0;
    while (kept < end && byte < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[byte]);
        byte += lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        ++kept;
    }
    return text.substr(0, byte);
}

bool is_finite_number(const Json* value) { return value != nullptr && value->is_number() && std::isfinite(value->get<double>()); }

} // namespace

NoticePost default_notice_post() {
    const HttpTransport http = default_http_transport();
    return [http](const std::string& url, const std::string& body, std::chrono::milliseconds timeout) -> std::optional<int> {
        HttpFailure failure;
        const std::optional<HttpAnswer> answer = http("POST", url, body, timeout, &failure);
        if (!answer) return std::nullopt;
        return answer->status;
    };
}

// ---- discord / slack ----

std::string truncate_content(const std::string& text, std::size_t max) {
    static const std::string suffix = "… (省略)";
    if (js::utf16_length(text) <= max) return text;
    return js::slice_units(text, max - js::utf16_length(suffix)) + suffix;
}

bool post_discord_webhook(const Json* url, const Json* text, const std::string& username, const NoticePost& post) {
    if (!cli::config::is_discord_webhook_url(js::nullish(url) ? std::string() : js::to_string(url)) || !js::truthy(text)) {
        return false;
    }
    try {
        Json body = Json::object();
        body["content"] = truncate_content(js::to_string(text));
        body["username"] = username;
        body["allowed_mentions"] = Json{{"parse", Json::array()}};
        return ok_status(post(js::to_string(url), lapilli::json::stringify(body), kNoticeTimeout));
    } catch (...) {
        return false;
    }
}

std::string sanitize_slack_text(const Json* value) {
    static const js::JsRegex broadcast("<!(channel|here)>", "gi");
    static const js::JsRegex mention("<@", "g");
    const std::string text = js::nullish(value) ? std::string() : js::to_string(value);
    const std::string safe = js::replace(broadcast, text, [](const js::RegexMatch& match) {
        return "<" + kZeroWidthSpace + "!" + match.groups[1].value_or("") + ">";
    });
    return js::replace(mention, safe, [](const js::RegexMatch&) { return "<" + kZeroWidthSpace + "@"; });
}

bool post_slack_webhook(const Json* url, const Json* text, const NoticePost& post) {
    if (!cli::config::is_slack_webhook_url(js::nullish(url) ? std::string() : js::to_string(url)) || !js::truthy(text)) {
        return false;
    }
    try {
        Json body = Json::object();
        body["text"] = sanitize_slack_text(text);
        return ok_status(post(js::to_string(url), lapilli::json::stringify(body), kNoticeTimeout));
    } catch (...) {
        return false;
    }
}

// ---- concordia ----

bool notify_concordia(const Json* base_url, const Json* session_id, const Json* text, const NoticePost& post) {
    if (!js::truthy(base_url) || !js::truthy(session_id)) return false;
    try {
        Json body = Json::object();
        put(body, "text", text);
        body["source"] = "revisor";
        const std::string url = trim_one_slash(base_url) + "/v1/sessions/"
            + lapilli::url::encode_uri_component(js::to_string(session_id)) + "/inject";
        return ok_status(post(url, lapilli::json::stringify(body), kNoticeTimeout));
    } catch (...) {
        return false;
    }
}

bool notify_concordia_chat(const Json* base_url, const Json* session_id, const Json* channel, const Json* author_label,
                           const Json* text, const NoticePost& post) {
    if (!js::truthy(base_url) || !js::truthy(session_id) || !js::truthy(text)) return false;
    try {
        static const Json default_channel("報告");
        static const Json default_author("Revisor");
        Json body = Json::object();
        put(body, "channel", channel == nullptr || channel->is_discarded() ? &default_channel : channel);
        body["session_id"] = *session_id;
        put(body, "author_label", author_label == nullptr || author_label->is_discarded() ? &default_author : author_label);
        body["text"] = *text;
        return ok_status(post(trim_one_slash(base_url) + "/v1/chat", lapilli::json::stringify(body), kNoticeTimeout));
    } catch (...) {
        return false;
    }
}

// ---- lifecycle ----

bool notify_pull_request_lifecycle(const Json* event, const Json* pull_request, const Json* base_url,
                                   const NoticePost& post) {
    const Json* session_id = js::coalesce(member(pull_request, "noticeSessionId"), member(pull_request, "sessionId"));
    if (!js::truthy(session_id) || !js::truthy(base_url)) return false;
    const Json channel("報告");
    const Json author("Revisor");
    const Json text(pull_request_lifecycle_message(event, pull_request));
    return notify_concordia_chat(base_url, session_id, &channel, &author, &text, post);
}

bool notify_pull_request_lifecycle_webhook(const Json* event, const Json* pull_request, const Json* url,
                                           const NoticePost& post) {
    if (!js::truthy(url) || !js::truthy(pull_request)) return false;
    const Json text(pull_request_lifecycle_message(event, pull_request));
    return post_discord_webhook(url, &text, "Revisor", post);
}

// ---- repository notifications ----

RepositoryNotifyDeps default_repository_notify_deps(const cli::Env& env, const std::string& cwd) {
    RepositoryNotifyDeps deps;
    deps.env = env;
    deps.cwd = cwd;
    deps.read_secret = [env](const std::string& name) { return cli::config::optional_webhook_secret(name, env); };
    deps.resolve_concordia_url = [cwd] {
        const Json enabled(true);
        return optional_concordia_url(cwd, &enabled);
    };
    deps.post = default_notice_post();
    return deps;
}

Json deliver_repository_notifications(const Json* targets, const Json* text, const Json& release,
                                      const RepositoryNotifyDeps& deps) {
    static const js::JsRegex target_pattern("^(discord|slack):([A-Za-z0-9_.-]+)$");
    Json results = Json::array();
    if (!js::is_array(targets)) return results;
    for (const Json& target : *targets) {
        std::string kind;
        std::string name;
        const std::string target_text = js::nullish(&target) ? std::string() : js::to_string(&target);
        if (auto match = target_pattern.exec(target_text)) {
            kind = match->groups[1].value_or("");
            name = match->groups[2].value_or("");
        } else if (target.is_string() && target.get<std::string>() == "concordia") {
            kind = "concordia";
        } else {
            continue;
        }
        bool sent = false;
        try {
            if (kind == "concordia") {
                const std::optional<std::string> base = deps.resolve_concordia_url ? deps.resolve_concordia_url()
                                                                                   : std::nullopt;
                if (base) {
                    try {
                        std::string url = *base;
                        if (!url.empty() && url.back() == '/') url.pop_back();
                        sent = ok_status(deps.post(url + "/v1/events/release-published",
                                                   lapilli::json::stringify(release), kNoticeTimeout));
                    } catch (...) {
                        sent = false;
                    }
                }
            } else {
                const std::optional<std::string> secret = deps.read_secret("webhook." + name);
                const Json url = secret ? Json(*secret) : Json(nullptr);
                sent = kind == "discord" ? post_discord_webhook(&url, text, "Revisor", deps.post)
                                         : post_slack_webhook(&url, text, deps.post);
            }
        } catch (...) {
            sent = false;
        }
        results.push_back(Json{{"target", target}, {"sent", sent}});
    }
    return results;
}

Json notify_repository_event(const Json& input, const RepositoryNotifyDeps& deps) {
    const Json* repository = member(&input, "repository");
    const std::string event = js::to_string(member(&input, "event"));
    const Json* targets = member(member(repository, "notify"), event);
    if (!js::is_array(targets) || targets->empty()) return Json::array();
    Json chosen = Json::array();
    for (const Json& target : *targets) {
        if (event == "release" || !(target.is_string() && target.get<std::string>() == "concordia")) chosen.push_back(target);
    }
    Json release = Json::object();
    put(release, "repository", member(repository, "repository"));
    for (const char* key : {"kind", "tag", "previousTag", "version", "title", "notice", "releaseUrl", "publishedAt"}) {
        put(release, key, member(&input, key));
    }
    return deliver_repository_notifications(&chosen, member(&input, "text"), release, deps);
}

// ---- review failure detail ----

Json output_tail(const Json* output) {
    const Json* text = member(output, "text");
    const std::string raw = js::is_string(text) ? trim_end(text->get<std::string>()) : std::string();
    if (raw.empty()) return nullptr;
    const std::vector<std::string> lines = js::split_lines(raw);
    constexpr std::size_t kMaxLines = 20;
    constexpr std::size_t kMaxChars = 2000;
    std::vector<std::string> kept_lines(lines.size() > kMaxLines ? lines.end() - kMaxLines : lines.begin(), lines.end());
    std::string kept = join_lines(kept_lines);
    const Json* truncated = member(output, "truncated");
    bool cut = lines.size() > kMaxLines || (truncated != nullptr && truncated->is_boolean() && truncated->get<bool>());
    if (js::utf16_length(kept) > kMaxChars) {
        kept = tail_units(kept, kMaxChars);
        const std::size_t first_break = kept.find('\n');
        if (first_break != std::string::npos) kept = kept.substr(first_break + 1);
        cut = true;
    }
    return Json{{"text", kept}, {"cut", cut}};
}

namespace {

std::string check_headline(const Json& check) {
    const Json* status = member(&check, "status");
    std::vector<std::string> parts;
    if (js::equals(status, "failed")) parts.push_back("失敗");
    else if (js::equals(status, "error")) parts.push_back("未実行 (実行エラー)");
    else parts.push_back(js::to_string(status));
    const Json* domain = member(&check, "domain");
    if (js::is_string(domain) && !domain->get<std::string>().empty()) parts.push_back("ドメイン " + domain->get<std::string>());
    const Json* failed = member(&check, "failed");
    const Json* total = member(&check, "total");
    if (is_finite_number(failed) && is_finite_number(total)) {
        parts.push_back(js::to_string(failed) + "/" + js::to_string(total) + " 件失敗");
    }
    const Json* exit_code = member(&check, "exitCode");
    if (!js::nullish(exit_code) && !exit_code->is_discarded()) parts.push_back("exit " + js::to_string(exit_code));
    const Json* run_id = member(&check, "runId");
    if (js::truthy(run_id)) parts.push_back("runId " + js::to_string(run_id));
    const Json* name = member(&check, "name");
    std::string joined;
    for (std::size_t i = 0; i < parts.size(); ++i) joined += (i > 0 ? " / " : "") + parts[i];
    return "- " + (js::nullish(name) ? std::string("(名前なし)") : js::to_string(name)) + ": " + joined;
}

} // namespace

std::vector<std::string> failed_check_lines(const Json* ci) {
    std::vector<const Json*> failing;
    if (js::is_array(ci)) {
        for (const Json& check : *ci) {
            if (!js::truthy(&check)) continue;
            const Json* status = member(&check, "status");
            if (js::equals(status, "failed") || js::equals(status, "error")) failing.push_back(&check);
        }
    }
    if (failing.empty()) return {};
    constexpr std::size_t kMaxChecks = 5;
    std::vector<std::string> lines{"失敗した登録チェック (" + std::to_string(failing.size()) + " 件):"};
    for (std::size_t i = 0; i < failing.size() && i < kMaxChecks; ++i) {
        const Json& check = *failing[i];
        lines.push_back(check_headline(check));
        const Json* reason = member(&check, "reason");
        if (js::truthy(reason)) lines.push_back("  理由: " + clip(js::to_string(reason), 500).text);
        const Json tail = output_tail(member(&check, "output"));
        if (!tail.is_null()) {
            lines.push_back(tail["cut"].get<bool>() ? "  出力 (末尾のみ。全文は PR 詳細の審査レポート):" : "  出力:");
            append(lines, indent(tail["text"].get<std::string>()));
        } else if (js::equals(member(&check, "status"), "failed")) {
            lines.push_back("  出力: 記録なし");
        }
    }
    if (failing.size() > kMaxChecks) {
        lines.push_back("- ほか " + std::to_string(failing.size() - kMaxChecks) + " 件 (PR 詳細の審査レポートを参照)");
    }
    return lines;
}

std::vector<std::string> review_error_lines(const Json* error) {
    if (js::nullish(error) || error->is_discarded() || js::trim(js::to_string(error)).empty()) {
        return {"理由: Revisor に失敗理由が記録されていません (審査 worker が理由を残さずに停止した可能性があります)。"};
    }
    constexpr std::size_t kMaxError = 2000;
    const Clipped clipped = clip(js::trim(js::to_string(error)), kMaxError);
    const std::vector<std::string> lines = js::split_lines(clipped.text);
    std::vector<std::string> out;
    if (lines.size() == 1) {
        out.push_back("理由: " + lines[0]);
    } else {
        out.push_back("理由:");
        append(out, indent(clipped.text, "  "));
    }
    if (clipped.clipped) out.push_back("  (理由は 2000 文字で切りました。全文は PR 詳細の審査レポート)");
    return out;
}

std::vector<std::string> failure_next_step_lines(bool has_failed_checks) {
    if (has_failed_checks) {
        return {"次の手: 上の失敗したチェックの理由と出力から原因を直し、commit して同じ PR を再提出してください。"};
    }
    return {"次の手: 理由がコードや設定の問題なら直して再提出してください。審査側の停止・中断 (worker 停止・Revisor 再起動など) なら、同じ head のまま再審査を依頼してください。"};
}

// ---- review completion ----

namespace {

std::vector<std::string> summarize_list(const Json* items) {
    std::vector<std::string> listed;
    if (!js::is_array(items)) return listed;
    constexpr std::size_t kMax = 5;
    for (std::size_t i = 0; i < items->size() && i < kMax; ++i) listed.push_back("- " + js::to_string(&(*items)[i]));
    if (items->size() > kMax) listed.push_back("- ほか " + std::to_string(items->size() - kMax) + " 件");
    return listed;
}

} // namespace

std::string review_completion_message(const Json& pull_request) {
    const Json* pr = &pull_request;
    const std::string label = js::to_string(member(pr, "repository")) + "#" + js::to_string(member(pr, "number"));
    const Json* check_status = member(pr, "checkStatus");
    const Json* ci = member(pr, "ci");
    std::vector<std::string> lines;
    if (js::equals(check_status, "test_ok")) {
        if (js::equals(member(pr, "status"), "merged")) {
            lines.push_back("✅ Revisor レビュー完了: " + label + " は Test OK で自動マージされました。");
            const Json* sha = member(pr, "mergeCommitSha");
            if (js::truthy(sha)) lines.push_back("マージコミット: " + js::slice_units(js::to_string(sha), 12));
            const Json* tag = member(pr, "releaseTag");
            if (js::truthy(tag)) lines.push_back("リリース: " + js::to_string(tag));
            const Json* url = member(pr, "releaseUrl");
            if (js::truthy(url)) lines.push_back(js::to_string(url));
        } else {
            lines.push_back("✅ Revisor レビュー完了: " + label + " は Open / Test OK です (マージ可能)。");
            lines.push_back("Discord の TestWorkflow フォーラムには「テスト開始OK」「マージOK」と投稿されます。動作確認はそのスレッドで記録してください。");
        }
    } else if (js::equals(check_status, "failed")) {
        lines.push_back("⚠️ Revisor レビュー失敗: " + label + " は審査を完了できませんでした。");
        append(lines, review_error_lines(member(pr, "error")));
        const std::vector<std::string> checks = failed_check_lines(ci);
        append(lines, checks);
        append(lines, failure_next_step_lines(!checks.empty()));
    } else {
        lines.push_back("🔴 Revisor レビュー完了: " + label + " はマージできません。");
        const Json* reasons = member(pr, "reasons");
        if (js::is_array(reasons) && !reasons->empty()) {
            lines.push_back("ブロック理由:");
            append(lines, summarize_list(reasons));
        }
        const std::vector<std::string> checks = failed_check_lines(ci);
        append(lines, checks);
        if (!checks.empty()) append(lines, failure_next_step_lines(true));
    }
    const Json* advisories = member(pr, "advisories");
    if (js::is_array(advisories) && !advisories->empty()) {
        lines.push_back("所見 (非ブロック):");
        append(lines, summarize_list(advisories));
    }
    const Json* question = member(pr, "humanQuestion");
    if (js::truthy(question)) lines.push_back(js::to_string(question));
    const Json block = review_block_lines(ci);
    if (block.is_array()) {
        for (const Json& line : block) lines.push_back(js::to_string(&line));
    }
    return join_lines(lines);
}

bool notify_review_completion(const Json* pull_request, const Json* base_url, const NoticePost& post) {
    const Json* session_id = js::coalesce(member(pull_request, "noticeSessionId"), member(pull_request, "sessionId"));
    if (!js::truthy(session_id) || !js::truthy(base_url)) return false;
    const Json text(review_completion_message(*pull_request));
    return notify_concordia(base_url, session_id, &text, post);
}

// ---- completion notice delivery ----

std::string completion_notice_key(const Json& pull_request) {
    Json identity = Json::array();
    for (const char* key : {"id", "jobId", "headSha", "checkStatus", "status", "mergeCommitSha"}) {
        const Json* value = member(&pull_request, key);
        identity.push_back(value == nullptr || value->is_discarded() ? Json(nullptr) : *value);
    }
    return lapilli::crypto::sha256_hex(lapilli::json::stringify(identity));
}

bool deliver_completion_notice(const ReporterStore& store, const Json& pull_request,
                               const std::function<bool(const Json& pull_request)>& send, const Clock& now,
                               const std::function<std::string()>& new_attempt) {
    const std::string key = completion_notice_key(pull_request);
    const std::string attempt = new_attempt ? new_attempt() : cli::new_random_uuid();
    const Json* id = member(&pull_request, "id");
    const Json id_value = id == nullptr ? Json(Json::value_t::discarded) : *id;
    bool claimed = false;
    store.update_pull_request_with(id_value, [&](const Json& current) {
        const Json* existing = member(member(&current, "completionNotice"), "key");
        if (completion_notice_key(current) != key || js::equals(existing, key)) return Json::object();
        claimed = true;
        Json notice = Json::object();
        notice["key"] = key;
        notice["attempt"] = attempt;
        notice["state"] = "sending";
        notice["startedAt"] = now();
        notice["finishedAt"] = nullptr;
        return Json{{"completionNotice", notice}};
    });
    if (!claimed) return false;

    bool accepted = false;
    try {
        accepted = send(pull_request);
    } catch (...) {
        // A transport failure is ambiguous: keep the evidence, never change the verdict.
    }
    const std::string state = accepted ? "accepted" : "unconfirmed";
    bool recorded = false;
    store.update_pull_request_with(id_value, [&](const Json& current) {
        const Json* notice = member(&current, "completionNotice");
        if (completion_notice_key(current) != key || !js::equals(member(notice, "attempt"), attempt)) return Json::object();
        recorded = true;
        Json next = notice != nullptr && notice->is_object() ? *notice : Json::object();
        next["state"] = state;
        next["finishedAt"] = now();
        return Json{{"completionNotice", next}};
    });
    if (recorded && store.append_pull_request_event) {
        Json event = Json::object();
        event["event"] = "completion_notice_" + state;
        event["tone"] = accepted ? "success" : "warning";
        event["message"] = accepted
            ? "Cc accepted the completion notice; agent consumption is not confirmed."
            : "Completion notice acceptance is unconfirmed. Reconcile Cc receipt before any resend.";
        store.append_pull_request_event(id_value, event);
    }
    return accepted;
}

} // namespace revisor::worker
