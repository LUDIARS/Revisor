// Domain: pr-notification
// The outcome of every review and merge, delivered to Concordia's POST /v1/revisor/notices
// (spec/feature/pr-lifecycle-notice.md, SPEC-CONCORDIA-NOTICES). Unlike the best-effort senders of
// notices.hpp, a notice waits in the state DB until Concordia has taken it: the server and the worker
// write it, the server sends it.
//
// Concordia keeps one event per notice text and `ts`, so a notice sent again after a lost answer (same
// text, same `ts`) is not a second event there.
#pragma once

#include "cli/context.hpp"
#include "store/db_port.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/json.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace revisor::worker {

using lapilli::Json;

/** What a notice is about, so that Concordia need not read the text. */
struct NoticeSubject {
    /** "merged", "bypass_merged", "failed", "action_required" or "review_passed" (not merged yet). */
    std::string event;
    std::string repository;
    std::int64_t pr_number = 0;
};

struct TerminalNotice {
    /** Equal for the same outcome of the same review attempt, whichever event reported it. */
    std::string key;
    std::string text;
    /** nullopt when the PR's repository or number is not one Concordia accepts: it refuses the whole notice then. */
    std::optional<NoticeSubject> subject{};
};

/**
 * What Concordia is told about `pull_request`: the review completion message once it is merged after a
 * Test OK, reviewed or failed; the lifecycle message for a merge past the review. nullopt while it is
 * queued, running or closed.
 */
std::optional<TerminalNotice> terminal_notice(const Json& pull_request);

struct WaitingNotice {
    std::int64_t id = 0;
    std::string text;
    /** When the outcome was recorded (Unix ms); sent as `ts`. */
    std::int64_t ts = 0;
    std::int64_t attempts = 0;
    std::int64_t next_attempt_at = 0;
    std::optional<NoticeSubject> subject{};
};

/** The table `concordia_notices` of the state DB. Thread-safety: thread-safe. */
class NoticeOutbox {
public:
    using Clock = std::function<std::int64_t()>;
    /** Opens `state_path` on first use. */
    explicit NoticeOutbox(std::string state_path, store::DbTarget target = {}, Clock now = {});

    /** False when a notice with this key was already written. */
    bool add(const TerminalNotice& notice);
    /** The oldest notice still to be delivered, due or not: notices leave in order. */
    std::optional<WaitingNotice> front();
    void delivered(std::int64_t id);
    /** Concordia will never take it. */
    void dropped(std::int64_t id, const std::string& reason);
    void postponed(std::int64_t id, std::int64_t next_attempt_at, const std::string& reason);
    /** Deletes the notices settled before `ts`; until then their key stops a second one. */
    void forget_settled_before(std::int64_t ts);
    void close();

private:
    store::Db& db();
    void settle(std::int64_t id, const char* state, const std::string& reason);
    std::string path_;
    store::DbTarget target_;
    Clock now_;
    std::mutex mutex_;
    std::unique_ptr<store::Db> db_;
};

/** POST `body` with `x-hub-token: token`: the status, or nullopt with `reason` when no answer came. */
using HubPost = std::function<std::optional<int>(const std::string& url, const std::string& token, const std::string& body,
                                                 std::string& reason)>;
HubPost default_hub_post();

struct NoticeSenderDeps {
    NoticeOutbox* outbox = nullptr;
    /** The key Concordia compares with its own; nullopt: none is configured, nothing is sent. */
    std::function<std::optional<std::string>()> token;
    /** Concordia's base URL; nullopt while the catalog does not name it. */
    std::function<std::optional<std::string>()> base_url;
    HubPost post;
    NoticeOutbox::Clock now;
    /** One line when deliveries start to fail, fail for another reason, or work again. Never holds the key. */
    std::function<void(const std::string&)> log;
};

/** Not thread-safe: one sender per state DB, in the server. */
class NoticeSender {
public:
    static constexpr std::int64_t kFirstRetryMs = 2'000;
    static constexpr std::int64_t kLongestRetryMs = 60'000;
    /** Older notices are dropped: the reader acts on them, and nobody waits for a week-old review. */
    static constexpr std::int64_t kExpiryMs = 7LL * 24 * 60 * 60 * 1000;

    explicit NoticeSender(NoticeSenderDeps deps) : deps_(std::move(deps)) {}
    /** Sends what is due, oldest first, and stops at the first notice that has to wait. Never throws. */
    void pass();

private:
    void send_due();
    void report(const std::string& problem);
    NoticeSenderDeps deps_;
    std::string problem_;
    std::int64_t swept_at_ = 0;
};

/** Runs a sender's pass every second on a thread of its own until stop(). */
class NoticeSchedule {
public:
    explicit NoticeSchedule(NoticeSender& sender);
    ~NoticeSchedule() { stop(); }
    NoticeSchedule(const NoticeSchedule&) = delete;
    NoticeSchedule& operator=(const NoticeSchedule&) = delete;
    void stop();

private:
    NoticeSender& sender_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopped_ = false;
    std::thread thread_;
};

} // namespace revisor::worker
