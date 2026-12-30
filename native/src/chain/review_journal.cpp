// Domain: review-chain
#include "chain/review_journal.hpp"

#include "common/js_date.hpp"

#include <utility>

namespace revisor::chain {

namespace {

constexpr const char* kSchema[] = {
    "CREATE TABLE IF NOT EXISTS review_facts (\n"
    "  seq INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "  job_id TEXT NOT NULL,\n"
    "  at INTEGER NOT NULL,\n"
    "  body TEXT NOT NULL\n"
    ")",
    "CREATE INDEX IF NOT EXISTS review_facts_job ON review_facts (job_id, seq)",
};

} // namespace

ReviewJournal::ReviewJournal(std::string state_path, store::DbTarget target, Clock now)
    : path_(std::move(state_path)), target_(std::move(target)),
      now_(now ? std::move(now) : Clock([] { return static_cast<std::int64_t>(js::now_millis()); })) {}

store::Db& ReviewJournal::db() {
    if (!db_) {
        auto opened = store::open_revisor_db(path_, target_);
        for (const char* sql : kSchema) opened->exec(sql);
        db_ = std::move(opened);
    }
    return *db_;
}

void ReviewJournal::add(const std::string& job_id, const Json& body) {
    std::lock_guard lock(mutex_);
    db().exec("INSERT INTO review_facts (job_id, at, body) VALUES (?, ?, ?)", {job_id, now_(), lapilli::json::stringify(body)});
}

std::vector<ReviewFact> ReviewJournal::read(std::string_view condition, const store::Params& params) {
    std::vector<ReviewFact> facts;
    for (const store::Row& row : db().query("SELECT seq, job_id, at, body FROM review_facts WHERE " + std::string(condition), params)) {
        facts.push_back({row.integer("seq"), row.integer("at"), row.text("job_id"), lapilli::json::parse(row.text("body"))});
    }
    return facts;
}

std::vector<ReviewFact> ReviewJournal::after(std::int64_t seq, std::size_t limit) {
    std::lock_guard lock(mutex_);
    return read("seq > ? ORDER BY seq LIMIT ?", {seq, static_cast<std::int64_t>(limit)});
}

std::int64_t ReviewJournal::last() {
    std::lock_guard lock(mutex_);
    return db().query("SELECT COALESCE(MAX(seq), 0) AS seq FROM review_facts").front().integer("seq");
}

std::vector<ReviewFact> ReviewJournal::of_job(const std::string& job_id) {
    std::lock_guard lock(mutex_);
    return read("job_id = ? ORDER BY seq", {job_id});
}

void ReviewJournal::forget_quiet_since(std::int64_t ts) {
    std::lock_guard lock(mutex_);
    db().exec("DELETE FROM review_facts WHERE job_id IN (SELECT job_id FROM review_facts GROUP BY job_id HAVING MAX(at) < ?)", {ts});
}

void ReviewJournal::close() {
    std::lock_guard lock(mutex_);
    db_.reset();
}

} // namespace revisor::chain
