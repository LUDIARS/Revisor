// Domain: service-link
#include "wire/review_orders.hpp"

#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/local_contracts.hpp"
#include "wire/params.hpp"
#include "worker/local_reporter.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>
#include <utility>

namespace revisor::wire {

using portus::ChainProblem;
using portus::ChainTree;
using portus::Json;
using portus::UnitEffect;
using Record = lapilli::Json;

namespace {

constexpr std::chrono::milliseconds kJournalInterval{200};
/** The unit numbers are the order in which they are added: "accept" is the first below the root. */
constexpr const char* kAccept = ".1";

struct Known {
    std::string_view code;
    ErrorCode number;
    const char* kind;
};
constexpr std::array<Known, 10> kKnown{{
    {failure_code::repository_not_found, ErrorCode::RepositoryNotFound, "repository-not-found"},
    {failure_code::base_mismatch, ErrorCode::BaseMismatch, "base-mismatch"},
    {failure_code::fast_lane_unavailable, ErrorCode::FastLaneUnavailable, "fast-lane-unavailable"},
    {failure_code::local_pr_not_found, ErrorCode::LocalPrNotFound, "local-pr-not-found"},
    {failure_code::pr_not_open, ErrorCode::PrNotOpen, "pr-not-open"},
    {failure_code::pr_already_merged, ErrorCode::PrAlreadyMerged, "pr-already-merged"},
    {failure_code::review_in_progress, ErrorCode::ReviewInProgress, "review-in-progress"},
    {failure_code::merge_in_progress, ErrorCode::MergeInProgress, "merge-in-progress"},
    {failure_code::head_not_found, ErrorCode::InvalidArgument, "head-not-found"},
    {failure_code::version_changed, ErrorCode::InvalidArgument, "version-changed"},
}};

const Known* known(const std::string& code) {
    const auto found = std::ranges::find(kKnown, std::string_view(code), &Known::code);
    return found == kKnown.end() ? nullptr : &*found;
}

bool in_flight(const Record& record) {
    const std::string status = text_of(record, "checkStatus");
    return status == "queued" || status == "running";
}

/** The params under the names of the HTTP API, whose rules hold here too. */
Record submission_of(const Json& params) {
    const Record given = from_wire(params);
    Record body = Record::object();
    for (const auto& [from, to] : {std::pair{"repository", "repository"}, {"headRef", "head_ref"}, {"baseRef", "base_ref"}, {"title", "title"},
                                   {"body", "body"}, {"author", "author"}, {"fastLane", "fast_lane"}, {"sessionId", "session_id"},
                                   {"sourceLinks", "source_links"}, {"labels", "labels"}, {"assignees", "assignees"}, {"reviewers", "reviewers"}}) {
        if (const Record* value = js::get(&given, from)) body[to] = *value;
    }
    try {
        return logic::validate_pull_request_submission(&body);
    } catch (const js::ThrownError& error) {
        refuse_params(error.what());
    }
}

portus::ChainOperation declaration(OperationNumber number, const char* name, std::int64_t timeout_ms, std::size_t units, std::size_t depth) {
    portus::ChainOperation out;
    out.operation = static_cast<std::uint16_t>(number);
    out.contract_version = kContractVersion;
    out.root_name = name;
    out.wait_ms = 1'000;
    out.timeout_ms = timeout_ms;
    out.retain_ms = 86'400'000;
    out.durable = true;
    // Every unit a review may have: a chain that runs into its limit in the middle would fail a sound review.
    out.required_units = units;
    out.required_depth = depth;
    return out;
}

} // namespace

ReviewOrders::ReviewOrders(ReviewSources sources, ChainLedger& ledger, chain::ReviewJournal& journal, Log log)
    : sources_(std::move(sources)), ledger_(ledger), journal_(journal), log_(std::move(log)) {}

portus::ChainOperation ReviewOrders::submit_declaration() { return declaration(OperationNumber::LocalPrSubmit, "local-pr-submit", 36'000'000, 57, 5); }
portus::ChainOperation ReviewOrders::review_declaration() { return declaration(OperationNumber::LocalPrReview, "local-pr-review", 35'160'000, 55, 4); }

std::vector<celeritas::ChainEntrance> ReviewOrders::entrances() {
    std::vector<celeritas::ChainEntrance> out;
    for (const bool submission : {true, false}) {
        out.push_back({.declaration = submission ? submit_declaration() : review_declaration(),
                       .errors = contract_errors(),
                       .check = [this, submission](const celeritas::Request& request) { return check(submission, request); },
                       .begin = [this, submission](const portus::ChainKey& key, const celeritas::Request& request) { begin(submission, key, request); }});
    }
    return out;
}

void ReviewOrders::resume(const portus::ChainRecord& record) {
    const std::lock_guard lock(mutex_);
    resumable_.emplace(record.key, record);
}

void ReviewOrders::start(celeritas::ChainService::Advance advance) {
    advance_ = std::move(advance);
    runner_ = std::thread([this] { run(); });
    watcher_ = std::thread([this] { watch(); });
}

void ReviewOrders::stop() {
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    wake_.notify_all();
    if (runner_.joinable()) runner_.join();
    if (watcher_.joinable()) watcher_.join();
}

// ---- the requests ----

ReviewOrders::Order ReviewOrders::read(bool submission, const Json& params) {
    if (submission) {
        known_members(params, {"ctx", "repository", "headRef", "title", "body", "baseRef", "author", "fastLane", "sessionId", "sourceLinks", "labels",
                               "assignees", "reviewers"});
        return {{}, true, submission_of(params)};
    }
    known_members(params, {"ctx", "localPrId", "fastLane", "force", "sessionId"});
    if (params.find("force") != nullptr) throw Refused(ErrorCode::Forbidden, false, "force is for the CLI alone");
    Record options = {{"fastLane", flag(params, "fastLane")}};
    if (const auto session = optional_text(params, "sessionId", 200)) options["noticeSessionId"] = *session;
    return {{}, false, {{"id", required_text(params, "localPrId", 96)}, {"options", std::move(options)}}};
}

void ReviewOrders::look_at(const Order& order) const {
    if (order.submission) {
        sources_.admit(order.input);
        return;
    }
    const Record record = sources_.pull_request(order.input["id"].get<std::string>());
    if (!record.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
    if (text_of(record, "status") == "merged") throw Refused(ErrorCode::PrAlreadyMerged, false, "the pull request is merged");
    if (text_of(record, "status") != "open") throw Refused(ErrorCode::PrNotOpen, false, "the pull request is not open");
    if (in_flight(record)) throw Refused(ErrorCode::ReviewInProgress, false, "a review of the pull request is running");
    if (order.input["options"]["fastLane"] == true) sources_.fast_lane();
}

std::optional<celeritas::Refusal> ReviewOrders::check(bool submission, const celeritas::Request& request) {
    try {
        if (request.caller.service != "concordia") throw Refused(ErrorCode::Forbidden, false, "the service is not a caller of this operation");
        const Order order = read(submission, request.params);
        // The same request again: the ledger answers with the chain, whatever has become of the pull request since.
        if (is_known(request, advance_)) return std::nullopt;
        const auto context = portus::parse_chain_context(request.params.at("ctx"));
        {
            const std::lock_guard lock(mutex_);
            if (stopped_) return celeritas::Refusal{.code = contract_errors().unavailable, .retryable = true, .message = "the server is stopping"};
            const auto left = context.value ? resumable_.find({request.caller.service, context.value->chain, context.value->call}) : resumable_.end();
            if (left != resumable_.end()) {
                if (left->second.operation == request.operation
                    && left->second.digest == portus::chain_request_digest(request.operation, request.contract_version, request.params)) {
                    return std::nullopt;
                }
                return celeritas::Refusal{.code = static_cast<std::uint16_t>(portus::ChainError::conflict), .message = "the chain was started with another request"};
            }
        }
        look_at(order);
        return std::nullopt;
    } catch (const Refused& refused) {
        return to_refusal(refused);
    } catch (const js::ThrownError& error) {
        const Known* found = known(error.code());
        if (found == nullptr) throw;
        return to_refusal(Refused(found->number, false, error.what()));
    }
}

void ReviewOrders::begin(bool submission, const portus::ChainKey& key, const celeritas::Request& request) {
    Order order = read(submission, request.params);
    order.key = key;
    std::optional<std::int64_t> started;
    {
        const std::lock_guard lock(mutex_);
        if (const auto left = resumable_.find(key); left != resumable_.end() && !left->second.envelope.trace.empty()) {
            const auto root = std::ranges::find(left->second.envelope.trace, key.call, &portus::ChainUnit::unit);
            if (root != left->second.envelope.trace.end()) started = root->started_at_ms;
        }
    }
    (void)advance_(key, [&](ChainTree& tree, std::int64_t now) {
        (void)tree.start(tree.call(), started.value_or(now));
        if (!submission) return;
        portus::UnitSpec accept;
        accept.name = "accept";
        accept.start = true;
        (void)tree.add(tree.call(), accept, started.value_or(now));
    });
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(order));
    }
    wake_.notify_all();
}

// ---- the runner ----

void ReviewOrders::run() {
    for (;;) {
        Order order;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopped_ || !queue_.empty(); });
            if (stopped_) return; // the next server goes on with the others
            order = std::move(queue_.front());
            queue_.pop_front();
        }
        run(order);
    }
}

void ReviewOrders::run(const Order& order) {
    std::string code;
    try {
        std::optional<portus::ChainRecord> left;
        {
            const std::lock_guard lock(mutex_);
            if (const auto found = resumable_.extract(order.key)) left = std::move(found.mapped());
        }
        if (left && rebuild(order, *left)) return;
        if (order.submission) submit(order);
        else retry(order);
        return;
    } catch (const js::ThrownError& error) {
        code = error.code();
        log_("Revisor service link: a review was not started: " + std::string(error.what()));
    } catch (const std::exception& error) {
        log_("Revisor service link: a review was not started: " + std::string(error.what()));
    }
    const Known* found = known(code);
    const ChainProblem problem{found != nullptr ? found->kind : order.submission ? "accept-failed" : "review-not-started", found == nullptr, std::nullopt};
    (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) {
        if (order.submission) {
            (void)tree.fail(tree.call() + kAccept, problem, found != nullptr ? UnitEffect::none : UnitEffect::unknown, now);
            (void)tree.finish(tree.call(), now);
        } else {
            (void)tree.fail(tree.call(), problem, UnitEffect::none, now);
        }
    });
}

void ReviewOrders::submit(const Order& order) {
    const std::string asked_at = js::iso_now();
    const Record record = sources_.submit(order.input);
    const bool reused = text_of(record, "createdAt") < asked_at;
    Record result = {{"reused", reused}};
    for (const auto& [name, member] : {std::pair{"localPrId", "id"}, {"number", "number"}, {"headSha", "headSha"}, {"baseSha", "baseSha"}}) {
        if (const Record* value = js::get(&record, member); !js::nullish(value)) result[name] = *value;
    }
    const std::string job_id = in_flight(record) ? text_of(record, "jobId") : std::string();
    // Before the caller learns of the review: a server that starts again finds it here.
    if (!job_id.empty()) ledger_.remember_job(order.key, job_id);
    accepted(order, to_wire(result), reused ? UnitEffect::none : UnitEffect::committed, to_wire(worker::review_data(record)), job_id, std::nullopt);
}

void ReviewOrders::retry(const Order& order) {
    const std::string id = order.input["id"].get<std::string>();
    const Record record = sources_.retry(id, order.input["options"]);
    const std::string job_id = text_of(record, "jobId");
    if (job_id.empty()) throw js::ThrownError("Error", "the pull request has no review");
    ledger_.remember_job(order.key, job_id);
    follow(order.key, job_id, {});
}

bool ReviewOrders::rebuild(const Order& order, const portus::ChainRecord& record) {
    const std::optional<std::string> job_id = ledger_.job_of(order.key);
    if (!order.submission) {
        if (job_id) follow(order.key, *job_id, {});
        return job_id.has_value();
    }
    const auto accept = std::ranges::find(record.envelope.trace, order.key.call + kAccept, &portus::ChainUnit::unit);
    if (!job_id || accept == record.envelope.trace.end() || accept->status != portus::UnitStatus::succeeded) return false;
    accepted(order, accept->result.value_or(Json::object()), accept->effect.value_or(UnitEffect::unknown), record.envelope.data.value_or(Json::object()), *job_id,
             accept->finished_at_ms);
    return true;
}

void ReviewOrders::accepted(const Order& order, const Json& result, UnitEffect effect, const Json& data, const std::string& job_id,
                            std::optional<std::int64_t> at) {
    std::string unit;
    (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) {
        const std::string accept = tree.call() + kAccept;
        const std::int64_t when = at.value_or(now);
        (void)tree.set_result(accept, result);
        (void)tree.finish(accept, when, effect);
        (void)tree.set_data(data, when);
        if (job_id.empty()) { // reviewed already
            (void)tree.finish(tree.call(), when);
            return;
        }
        portus::UnitSpec review;
        review.name = "review";
        review.after = accept;
        review.start = true;
        unit = tree.add(tree.call(), review, when).unit;
    });
    if (!unit.empty()) follow(order.key, job_id, unit);
}

// ---- the reviews ----

void ReviewOrders::follow(const portus::ChainKey& key, const std::string& job_id, const std::string& unit) {
    const std::lock_guard lock(mutex_);
    if (followers_.empty()) journal_seq_ = journal_.last();
    Follower follower{key, job_id, unit, chain::ReviewTree(unit)};
    if (apply(follower, journal_.of_job(job_id))) followers_.push_back(std::move(follower));
}

bool ReviewOrders::apply(Follower& follower, const std::vector<chain::ReviewFact>& facts) {
    bool over = false;
    const bool here = advance_(follower.key, [&](ChainTree& tree, std::int64_t) {
        for (const chain::ReviewFact& fact : facts) {
            if (fact.job_id != follower.job_id || fact.seq <= follower.seq) continue;
            follower.review.apply(tree, fact);
            follower.seq = fact.seq;
            const portus::ChainUnit* review = follower.unit.empty() ? nullptr : tree.find(follower.unit);
            if (review == nullptr || !portus::is_terminal(review->status)) continue;
            // Another review took its place: the whole submission is out of date, not only one of its parts.
            if (review->error && review->error->kind == "superseded") (void)tree.fail(tree.call(), *review->error, UnitEffect::none, fact.at_ms);
            else (void)tree.finish(tree.call(), fact.at_ms);
        }
        over = tree.finished();
    });
    return here && !over;
}

void ReviewOrders::read_journal() {
    const std::lock_guard lock(mutex_);
    if (followers_.empty()) return;
    const std::vector<chain::ReviewFact> facts = journal_.after(journal_seq_);
    if (facts.empty()) return;
    std::erase_if(followers_, [&](Follower& follower) {
        const bool any = std::ranges::any_of(facts, [&](const chain::ReviewFact& fact) { return fact.job_id == follower.job_id; });
        return any && !apply(follower, facts);
    });
    journal_seq_ = facts.back().seq;
}

void ReviewOrders::watch() {
    std::string problem;
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            if (wake_.wait_for(lock, kJournalInterval, [this] { return stopped_; })) return;
        }
        try {
            read_journal();
            problem.clear();
        } catch (const std::exception& error) {
            // Said once for as long as it lasts; the DB is read again at the next pass.
            if (problem != error.what()) log_("Revisor service link: the reviews cannot be followed: " + std::string(error.what()));
            problem = error.what();
        }
    }
}

} // namespace revisor::wire
