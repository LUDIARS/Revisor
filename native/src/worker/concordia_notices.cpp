// Domain: pr-notification
#include "worker/concordia_notices.hpp"

#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "worker/local_reporter.hpp"
#include "worker/notices.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/http/client.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace revisor::worker {

namespace {

constexpr const char* kSchema[] = {
    "CREATE TABLE IF NOT EXISTS concordia_notices (\n"
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "  notice_key TEXT NOT NULL UNIQUE,\n"
    "  text TEXT NOT NULL,\n"
    "  ts INTEGER NOT NULL,\n"
    "  state TEXT NOT NULL DEFAULT 'waiting',\n"
    "  attempts INTEGER NOT NULL DEFAULT 0,\n"
    "  next_attempt_at INTEGER NOT NULL DEFAULT 0,\n"
    "  reason TEXT,\n"
    "  settled_at INTEGER,\n"
    "  event TEXT,\n"
    "  repository TEXT,\n"
    "  pr_number INTEGER\n"
    ")",
    "CREATE INDEX IF NOT EXISTS concordia_notices_state ON concordia_notices (state, id)",
};

/** Concordia refuses a text over 64 KiB; at most three bytes a UTF-16 unit. */
constexpr std::size_t kMaxTextUnits = 20'000;
constexpr std::int64_t kKeepSettledMs = 30LL * 24 * 60 * 60 * 1000;
constexpr std::int64_t kSweepIntervalMs = 60LL * 60 * 1000;
constexpr std::chrono::milliseconds kPostTimeout{5'000};
constexpr std::chrono::seconds kPassInterval{1};

std::int64_t system_now() { return js::now_millis(); }

/** What the text of the notice itself is at fault for: sending it again cannot help. */
bool refused_for_good(int status) { return status == 400 || status == 413 || status == 422; }

/** Concordia takes a repository name of up to 200 printable ASCII bytes without '#' and a number up to 1e9. */
std::optional<NoticeSubject> subject_of(const std::string& event, const Json& repository, const Json& number) {
    if (!repository.is_string() || !number.is_number()) return std::nullopt;
    const auto& name = repository.get_ref<const std::string&>();
    const bool plain = std::all_of(name.begin(), name.end(), [](char c) { return c > ' ' && c < '\x7f' && c != '#'; });
    const double value = number.get<double>();
    if (name.empty() || name.size() > 200 || !plain || !(value >= 1 && value <= 1e9) || std::floor(value) != value) {
        return std::nullopt;
    }
    return NoticeSubject{event, name, static_cast<std::int64_t>(value)};
}

} // namespace

std::optional<TerminalNotice> terminal_notice(const Json& pull_request) {
    const auto field = [&pull_request](const char* key) {
        const Json* value = js::get(&pull_request, key);
        return value == nullptr || value->is_discarded() ? Json(nullptr) : *value;
    };
    const Json check_status = field("checkStatus");
    const bool test_ok = check_status == "test_ok";
    TerminalNotice notice;
    Json identity = Json::array({field("id")});
    Json event;
    if (field("status") == "merged") {
        event = js::truthy(js::get(&pull_request, "bypassMerge")) ? "bypass_merged" : "merged";
        identity.push_back("merged");
        notice.text = test_ok && event == "merged" ? review_completion_message(pull_request)
                                                   : pull_request_lifecycle_message(&event, &pull_request);
    } else if (field("status") == "open" && (test_ok || check_status == "failed" || check_status == "action_required")) {
        for (const char* key : {"jobId", "headSha", "checkStatus", "error", "reasons"}) identity.push_back(field(key));
        event = test_ok ? Json("review_passed") : check_status;
        notice.text = review_completion_message(pull_request);
    } else {
        return std::nullopt;
    }
    notice.key = lapilli::crypto::sha256_hex(lapilli::json::stringify(identity));
    notice.text = js::slice_units(notice.text, kMaxTextUnits);
    notice.subject = subject_of(event.get<std::string>(), field("repository"), field("number"));
    return notice;
}

// ---- the outbox ----

NoticeOutbox::NoticeOutbox(std::string state_path, store::DbTarget target, Clock now)
    : path_(std::move(state_path)), target_(std::move(target)), now_(now ? std::move(now) : Clock(system_now)) {}

store::Db& NoticeOutbox::db() {
    if (!db_) {
        auto opened = store::open_revisor_db(path_, target_);
        for (const char* sql : kSchema) opened->exec(sql);
        db_ = std::move(opened);
    }
    return *db_;
}

bool NoticeOutbox::add(const TerminalNotice& notice) {
    std::lock_guard lock(mutex_);
    store::Params values{notice.key, notice.text, now_()};
    if (notice.subject) {
        values.insert(values.end(), {notice.subject->event, notice.subject->repository, notice.subject->pr_number});
    } else {
        values.resize(values.size() + 3); // NULL
    }
    return db().exec("INSERT INTO concordia_notices (notice_key, text, ts, event, repository, pr_number)"
                     " VALUES (?, ?, ?, ?, ?, ?) ON CONFLICT(notice_key) DO NOTHING",
                     values)
               .changes
        > 0;
}

std::optional<WaitingNotice> NoticeOutbox::front() {
    std::lock_guard lock(mutex_);
    const auto row = store::query_one(db(),
        "SELECT id, text, ts, attempts, next_attempt_at, event, repository, pr_number"
        " FROM concordia_notices WHERE state = 'waiting' ORDER BY id LIMIT 1");
    if (!row) return std::nullopt;
    WaitingNotice notice{row->integer("id"), row->text("text"), row->integer("ts"), row->integer("attempts"),
                         row->integer("next_attempt_at")};
    if (!row->is_null("event")) {
        notice.subject = NoticeSubject{row->text("event"), row->text("repository"), row->integer("pr_number")};
    }
    return notice;
}

void NoticeOutbox::settle(std::int64_t id, const char* state, const std::string& reason) {
    std::lock_guard lock(mutex_);
    db().exec("UPDATE concordia_notices SET state = ?, text = '', reason = ?, settled_at = ? WHERE id = ?",
              {std::string(state), reason, now_(), id});
}

void NoticeOutbox::delivered(std::int64_t id) { settle(id, "delivered", ""); }

void NoticeOutbox::dropped(std::int64_t id, const std::string& reason) { settle(id, "dropped", reason); }

void NoticeOutbox::postponed(std::int64_t id, std::int64_t next_attempt_at, const std::string& reason) {
    std::lock_guard lock(mutex_);
    db().exec("UPDATE concordia_notices SET attempts = attempts + 1, next_attempt_at = ?, reason = ? WHERE id = ?",
              {next_attempt_at, reason, id});
}

void NoticeOutbox::forget_settled_before(std::int64_t ts) {
    std::lock_guard lock(mutex_);
    db().exec("DELETE FROM concordia_notices WHERE state <> 'waiting' AND settled_at < ?", {ts});
}

void NoticeOutbox::close() {
    std::lock_guard lock(mutex_);
    db_.reset();
}

// ---- sending ----

HubPost default_hub_post() {
    return [](const std::string& url, const std::string& token, const std::string& body,
              std::string& reason) -> std::optional<int> {
        lapilli::http::ClientRequest request;
        request.method = "POST";
        request.url = url;
        request.headers.emplace_back("content-type", "application/json");
        request.headers.emplace_back("x-hub-token", token);
        request.body = body;
        request.redirect = lapilli::http::RedirectMode::manual;
        request.timeout = kPostTimeout;
        request.connect_timeout = kPostTimeout;
        request.max_body = 64u * 1024u;
        lapilli::http::FetchFailure failure;
        const auto response = lapilli::http::try_fetch(request, &failure);
        if (!response) {
            reason = std::string("no answer (") + lapilli::http::kind_name(failure.kind) + ")";
            return std::nullopt;
        }
        return response->status;
    };
}

void NoticeSender::report(const std::string& problem) {
    if (problem == problem_) return;
    problem_ = problem;
    if (!deps_.log) return;
    deps_.log(problem.empty() ? std::string("Revisor delivers notices to Concordia again.")
                              : "Revisor keeps its notices until Concordia takes them: " + problem);
}

void NoticeSender::send_due() {
    std::optional<std::string> token;
    std::optional<std::string> base;
    while (const std::optional<WaitingNotice> notice = deps_.outbox->front()) {
        const std::int64_t now = deps_.now ? deps_.now() : system_now();
        if (now - notice->ts > kExpiryMs) {
            deps_.outbox->dropped(notice->id, "expired");
            continue;
        }
        if (notice->next_attempt_at > now) return;
        if (!token) token = deps_.token();
        // Without a key the notices stay; they leave once the key is back, or expire.
        if (!token) return report("no key is configured");
        std::string reason;
        std::optional<int> status;
        if (!base) base = deps_.base_url();
        if (!base) {
            reason = "the service catalog does not name concordia";
        } else {
            Json body = Json::object();
            body["text"] = notice->text;
            body["ts"] = notice->ts;
            if (notice->subject) {
                body["event"] = notice->subject->event;
                body["repository"] = notice->subject->repository;
                body["prNumber"] = notice->subject->pr_number;
            }
            status = deps_.post((base->ends_with('/') ? base->substr(0, base->size() - 1) : *base) + "/v1/revisor/notices",
                                *token, lapilli::json::stringify(body), reason);
        }
        if (status && *status >= 200 && *status <= 299) {
            deps_.outbox->delivered(notice->id);
            report("");
            continue;
        }
        if (status) reason = "HTTP " + std::to_string(*status);
        if (status && refused_for_good(*status)) {
            deps_.outbox->dropped(notice->id, reason);
            if (deps_.log) deps_.log("Revisor dropped a notice Concordia refused: " + reason);
            continue;
        }
        const std::int64_t doublings = std::min<std::int64_t>(notice->attempts, 10);
        deps_.outbox->postponed(notice->id, now + std::min(kFirstRetryMs << doublings, kLongestRetryMs), reason);
        return report(reason);
    }
    const std::int64_t now = deps_.now ? deps_.now() : system_now();
    if (now - swept_at_ < kSweepIntervalMs) return;
    swept_at_ = now;
    deps_.outbox->forget_settled_before(now - kKeepSettledMs);
}

void NoticeSender::pass() {
    try {
        send_due();
    } catch (const std::exception& error) {
        // The state DB or the key could not be read; the next pass tries again.
        report(error.what());
    }
}

NoticeSchedule::NoticeSchedule(NoticeSender& sender)
    : sender_(sender), thread_([this] {
          std::unique_lock lock(mutex_);
          while (!stopped_) {
              lock.unlock();
              sender_.pass();
              lock.lock();
              wake_.wait_for(lock, kPassInterval, [this] { return stopped_; });
          }
      }) {}

void NoticeSchedule::stop() {
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

} // namespace revisor::worker
