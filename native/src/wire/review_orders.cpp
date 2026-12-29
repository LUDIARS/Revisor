// Domain: service-link
#include "wire/review_orders.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/local_contracts.hpp"
#include "wire/failures.hpp"
#include "wire/params.hpp"
#include "worker/local_reporter.hpp"

#include <algorithm>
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

bool ReviewOrders::resume(const portus::ChainRecord& record, celeritas::ChainService& chains) {
    const bool submission = record.operation == submit_declaration().operation;
    if (!submission && record.operation != review_declaration().operation) return false;
    const auto row_of = [&record](const std::string& unit) -> const portus::ChainUnit* {
        const auto found = std::ranges::find(record.envelope.trace, unit, &portus::ChainUnit::unit);
        return found == record.envelope.trace.end() ? nullptr : &*found;
    };
    const portus::ChainUnit* root = row_of(record.key.call);
    const portus::ChainUnit* taken = submission ? row_of(record.key.call + kAccept) : root;
    const std::string job_id = ledger_.job_of(record.key).value_or("");
    // Without this the review may not have been asked for: the request is carried out again, which submits nothing twice.
    const bool reviewing = !job_id.empty() && taken != nullptr && (!submission || taken->status == portus::UnitStatus::succeeded);
    Order order;
    if (!reviewing) {
        const std::optional<Json> params = ledger_.request_of(record.key);
        if (!params) return false;
        try {
            order = read(submission, *params);
        } catch (const Refused&) {
            return false; // an older server took it
        }
        order.key = record.key;
    }
    const std::lock_guard lock(mutex_);
    if (followers_.empty()) journal_seq_ = journal_.last();
    const std::vector<chain::ReviewFact> facts = reviewing ? journal_.of_job(job_id) : std::vector<chain::ReviewFact>();
    Follower follower{record.key, job_id, "", {}};
    bool over = false;
    const bool goes_on = chains.rebuild(record, submission ? submit_declaration() : review_declaration(), [&](ChainTree& tree, std::int64_t now) {
        open(submission, tree, root != nullptr ? root->started_at_ms.value_or(now) : now);
        if (!reviewing) return;
        if (submission) {
            follower.unit = accept(tree, taken->result.value_or(Json::object()), taken->effect.value_or(UnitEffect::unknown),
                                   record.envelope.data.value_or(Json::object()), false, taken->finished_at_ms.value_or(now));
        }
        follower.review = chain::ReviewTree(follower.unit);
        apply(tree, follower, facts);
        over = tree.finished();
    });
    if (!goes_on) return false;
    if (!reviewing) queue_.push_back(std::move(order));
    else if (!over) followers_.push_back(std::move(follower));
    return true;
}

void ReviewOrders::start(celeritas::ChainService::Advance advance) {
    advance_ = std::move(advance);
    runner_ = std::thread([this] { run(); });
    watcher_ = std::thread([this] { watch(); });
}

void ReviewOrders::close() {
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    wake_.notify_all();
}

void ReviewOrders::stop() {
    close();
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
        {
            const std::lock_guard lock(mutex_);
            if (stopped_) return celeritas::Refusal{.code = contract_errors().unavailable, .retryable = true, .message = "the server is stopping"};
        }
        look_at(order);
        return std::nullopt;
    } catch (const Refused& refused) {
        return to_refusal(refused);
    } catch (const js::ThrownError& error) {
        const KnownFailure* found = known_failure(error.code());
        if (found == nullptr) throw;
        return to_refusal(Refused(found->number, false, error.what()));
    }
}

void ReviewOrders::begin(bool submission, const portus::ChainKey& key, const celeritas::Request& request) {
    Order order = read(submission, request.params);
    order.key = key;
    ledger_.remember_request(key, request.params);
    (void)advance_(key, [&](ChainTree& tree, std::int64_t now) { open(submission, tree, now); });
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(order));
    }
    wake_.notify_all();
}

void ReviewOrders::open(bool submission, ChainTree& tree, std::int64_t at) {
    (void)tree.start(tree.call(), at);
    if (!submission) return;
    portus::UnitSpec accept;
    accept.name = "accept";
    accept.start = true;
    (void)tree.add(tree.call(), accept, at);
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
        if (order.submission) submit(order);
        else retry(order);
        return;
    } catch (const js::ThrownError& error) {
        code = error.code();
        log_("Revisor service link: a review was not started: " + std::string(error.what()));
    } catch (const std::exception& error) {
        log_("Revisor service link: a review was not started: " + std::string(error.what()));
    }
    const KnownFailure* found = known_failure(code);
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
    std::string unit;
    (void)advance_(order.key, [&](ChainTree& tree, std::int64_t now) {
        unit = accept(tree, to_wire(result), reused ? UnitEffect::none : UnitEffect::committed, to_wire(worker::review_data(record)), job_id.empty(), now);
    });
    if (!unit.empty()) follow(order.key, job_id, unit);
}

void ReviewOrders::retry(const Order& order) {
    const std::string id = order.input["id"].get<std::string>();
    const Record record = sources_.retry(id, order.input["options"]);
    const std::string job_id = text_of(record, "jobId");
    if (job_id.empty()) throw js::ThrownError("Error", "the pull request has no review");
    ledger_.remember_job(order.key, job_id);
    follow(order.key, job_id, {});
}

std::string ReviewOrders::accept(ChainTree& tree, const Json& result, UnitEffect effect, const Json& data, bool reviewed, std::int64_t at) {
    const std::string accepted = tree.call() + kAccept;
    (void)tree.set_result(accepted, result);
    (void)tree.finish(accepted, at, effect);
    (void)tree.set_data(data, at);
    if (reviewed) {
        (void)tree.finish(tree.call(), at);
        return "";
    }
    portus::UnitSpec review;
    review.name = "review";
    review.after = accepted;
    review.start = true;
    return tree.add(tree.call(), review, at).unit;
}

// ---- the reviews ----

void ReviewOrders::follow(const portus::ChainKey& key, const std::string& job_id, const std::string& unit) {
    const std::lock_guard lock(mutex_);
    if (followers_.empty()) journal_seq_ = journal_.last();
    Follower follower{key, job_id, unit, chain::ReviewTree(unit)};
    if (apply(follower, journal_.of_job(job_id))) followers_.push_back(std::move(follower));
}

void ReviewOrders::apply(ChainTree& tree, Follower& follower, const std::vector<chain::ReviewFact>& facts) {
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
}

bool ReviewOrders::apply(Follower& follower, const std::vector<chain::ReviewFact>& facts) {
    bool over = false;
    const bool here = advance_(follower.key, [&](ChainTree& tree, std::int64_t) {
        apply(tree, follower, facts);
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
