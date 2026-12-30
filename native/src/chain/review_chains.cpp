// Domain: review-chain
#include "chain/review_chains.hpp"

#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"

#include "lapilli/fs.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <ranges>
#include <utility>
#include <variant>

namespace revisor::chain {

using portus::ChainError;
using portus::ChainHostOutput;
using portus::ChainHttpAnswer;
using portus::ChainKey;

namespace {

/** The number of the operation inside this DB: the records and the digests hold it. Never reused. */
constexpr std::uint16_t kReviewOperation = 1;
/** The screens share one caller: whoever holds the page's session token. */
const portus::ChainPeer kScreen{"browser", ""};

constexpr std::chrono::milliseconds kJournalInterval{200};
/** Longer than the DB takes to answer once waitMs has passed. */
constexpr std::int64_t kAnswerMarginMs = 5'000;
/** Requests that may wait at the same time; the server's handler threads also serve the health check. */
constexpr std::size_t kMaxWaiting = 8;
/** How often a server without the ledger looks whether it is free. */
constexpr std::chrono::milliseconds kOwnerInterval{1000};
constexpr std::int64_t kSilenceCheckMs = 10'000;
constexpr int kSilentChecks = 3;
constexpr std::int64_t kSweepMs = 60LL * 60 * 1000;
/** Past the longest review and the time its chain can be read. */
constexpr std::int64_t kKeepFactsMs = 3LL * 24 * 60 * 60 * 1000;

portus::ChainOperation review_operation() {
    portus::ChainOperation operation;
    operation.operation = kReviewOperation;
    operation.root_name = "local-pr-review";
    operation.timeout_ms = 35'160'000;
    operation.retain_ms = 86'400'000;
    operation.durable = true;
    // Every unit a review may have: a chain that runs into its limit in the middle would fail a sound review.
    operation.required_units = 55;
    operation.required_depth = 4; // the root, checks, tests, bundle
    return operation;
}

portus::ChainHostOptions host_options() {
    portus::ChainHostOptions options;
    options.max_body_bytes = portus::kChainJsonMaxEnvelopeBytes;
    return options;
}

/** The file whose holder has the chains of the DB, however the path of the DB was written. */
std::string owner_path(const std::string& state_path, const store::DbTarget& target) {
    return lapilli::fs::to_utf8(std::filesystem::weakly_canonical(lapilli::fs::from_utf8(target.path.value_or(state_path)))) + ".chains";
}

/** The HTTP status of a refusal of the operation itself (spec/interface/local-pr.md, local-pr.review). */
int status_of(const std::string& code) {
    if (code == failure_code::local_pr_not_found) return 404;
    if (code == failure_code::invalid_argument) return 400;
    return 409;
}

} // namespace

struct ReviewChains::Request {
    std::string local_pr_id;
    portus::ChainContext context;
    std::string digest;
    ChainKey key;
    Json options = Json::object();
};

ReviewChains::ReviewChains(ReviewChainsOptions options)
    : options_([&] {
          if (!options.now) options.now = [] { return static_cast<std::int64_t>(js::now_millis()); };
          if (!options.log) options.log = [](const std::string&) {};
          return std::move(options);
      }()),
      journal_(options_.state_path, options_.target, options_.now), store_(options_.state_path, options_.target),
      owner_path_(owner_path(options_.state_path, options_.target)) {
    take_over();
    thread_ = std::thread([this] { run(); });
}

void ReviewChains::stop() {
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    wake_.notify_all();
    answered_.notify_all();
    if (thread_.joinable()) thread_.join();
    {
        // A review that is being started is still written down here; after that nothing is.
        Lock lock(mutex_);
        answered_.wait(lock, [&] { return starting_.empty(); });
        owner_.reset();
    }
    journal_.close();
}

// ---- after a restart ----

bool ReviewChains::take_over() {
    try {
        if (!owner_) owner_ = store::ExclusiveFile::try_hold(owner_path_);
        if (!owner_) {
            report("another server has the chains of this DB; this one takes them once it ends");
            return false;
        }
        host_.emplace(host_options());
        resume();
        if (!problem_.empty()) options_.log("Revisor follows the reviews.");
        problem_.clear();
        return true;
    } catch (const std::exception& error) {
        host_.reset();
        known_.clear();
        followers_.clear();
        report(error.what());
        return false;
    }
}

void ReviewChains::report(const std::string& problem) {
    if (problem_ != problem) options_.log("Revisor could not follow the reviews: " + problem);
    problem_ = problem;
}

void ReviewChains::resume() {
    // What was queued before is followed by a stored chain, or by none.
    journal_seq_ = journal_.last();
    for (const StoredChain& chain : store_.load()) resume(chain);
    carry({});
}

void ReviewChains::resume(const StoredChain& chain) {
    ChainHostOutput out;
    known_.insert(chain.key);
    if (chain.record) {
        if (!host_->restore(*chain.record, review_operation(), now(), out)) out.forget.push_back(chain.key);
        carry(std::move(out));
        return;
    }
    // The worker went on without this server. Accepted as at the first time and told the same facts, the chain has the
    // same units and the same seq as the caller has seen.
    const portus::ChainAdmission admission =
        host_->accept(kScreen, review_operation(), chain.context, chain.digest, {0, 0, portus::ChainEncoding::json, true}, chain.accepted_at, out);
    if (admission.kind != portus::ChainAdmission::Kind::started) {
        out.forget.push_back(chain.key);
        carry(std::move(out));
        return;
    }
    carry(std::move(out));
    follow({chain.key, chain.job_id, {}, {}}, now());
}

// ---- the requests ----

std::optional<ChainHttpAnswer> ReviewChains::parse(const std::string& local_pr_id, std::string_view body, Request& request) const {
    const auto invalid = [](const std::string& message) {
        return portus::chain_http_refusal(400, {portus::to_string(ChainError::invalid_argument), false, message});
    };
    auto start = portus::parse_chain_start(body);
    if (!start.value) return invalid(start.problem);
    portus::Json& params = start.value->params;
    for (const auto& [key, value] : params.members()) {
        if (key == "ctx") continue;
        if (key == "force") return portus::chain_http_refusal(ChainError::forbidden); // the CLI's alone
        if (key == "localPrId" ? value.as_string() != local_pr_id : key == "fastLane" ? !value.is_bool() : key != "sessionId" || !value.is_string()) {
            return invalid("params: '" + key + "' is not accepted");
        }
    }
    params.set("localPrId", local_pr_id);
    request.local_pr_id = local_pr_id;
    request.context = start.value->context;
    request.digest = portus::chain_request_digest(kReviewOperation, 1, params);
    request.key = {kScreen.service, request.context.chain, request.context.call};
    request.options["fastLane"] = params.at("fastLane").as_bool();
    if (const std::string& session = params.at("sessionId").as_string(); !session.empty()) request.options["noticeSessionId"] = session;
    return std::nullopt;
}

ChainHttpAnswer ReviewChains::start(const std::string& local_pr_id, std::string_view body) {
    Request request;
    if (const auto refusal = parse(local_pr_id, body, request)) return *refusal;
    Lock lock(mutex_);
    // The same request sent twice at once: the second waits until the first is in the ledger.
    answered_.wait(lock, [&] { return stopped_ || !starting_.contains(request.key); });
    if (!serving()) return portus::chain_http_refusal(ChainError::unavailable);
    if (slots_.size() >= kMaxWaiting) request.context.wait_ms = 1;
    if (!known_.contains(request.key)) return begin(lock, request);
    ChainHostOutput out;
    const portus::ChainDestination to = open_slot();
    const portus::ChainAdmission admission = host_->accept(kScreen, review_operation(), request.context, request.digest, to, now(), out);
    carry(std::move(out));
    if (admission.kind == portus::ChainAdmission::Kind::refused) {
        slots_.erase(to.connection);
        return portus::chain_http_refusal(admission.error);
    }
    return wait(lock, to);
}

ChainHttpAnswer ReviewChains::begin(Lock& lock, Request& request) {
    // What the ledger would refuse is refused before a review starts.
    const std::int64_t accepted_at = now();
    const portus::ChainOperation operation = review_operation();
    if (request.context.deadline_ms && *request.context.deadline_ms <= accepted_at) return portus::chain_http_refusal(ChainError::invalid_argument);
    if (request.context.call != "1" || request.context.unit_limit < operation.required_units) return portus::chain_http_refusal(ChainError::limit_exceeded);
    if (host_->active() >= portus::ChainHostOptions{}.max_active_per_service) return portus::chain_http_refusal(ChainError::busy);

    starting_.insert(request.key);
    lock.unlock();
    std::string job_id;
    std::optional<ChainHttpAnswer> refusal;
    try {
        const Json pull_request = options_.start_review(request.local_pr_id, request.options);
        const Json* job = js::get(&pull_request, "jobId");
        if (js::nullish(job)) refusal = portus::chain_http_refusal(ChainError::unavailable);
        else job_id = js::to_string(job);
    } catch (const js::ThrownError& error) {
        const std::string code = error.code().empty() ? "REVISOR_REVIEW_NOT_STARTED" : error.code();
        refusal = portus::chain_http_refusal(status_of(code), {code, false, error.what()});
    } catch (const std::exception& error) {
        refusal = portus::chain_http_refusal(409, {"REVISOR_REVIEW_NOT_STARTED", false, error.what()});
    }
    lock.lock();
    starting_.erase(request.key);
    answered_.notify_all();
    wake_.notify_all(); // for the reviews that waited unclaimed
    if (refusal) return *refusal;

    // The review runs from here on, whether the caller learns of it or not.
    ChainHostOutput out;
    const portus::ChainDestination to = open_slot();
    // What the start took counts as part of the wait.
    const portus::ChainAdmission admission = host_->accept(kScreen, operation, request.context, request.digest, to, accepted_at, out);
    if (admission.kind == portus::ChainAdmission::Kind::refused) {
        slots_.erase(to.connection);
        return portus::chain_http_refusal(admission.error);
    }
    known_.insert(request.key);
    store_.add({request.key, job_id, request.digest, request.context, accepted_at, std::nullopt});
    carry(std::move(out));
    follow({request.key, job_id, {}, {}}, now());
    wake_.notify_all();
    return wait(lock, to);
}

ChainHttpAnswer ReviewChains::read(std::string_view chain, std::string_view call, std::string_view query) {
    const auto request = portus::parse_chain_http_read(chain, call, query);
    if (!request.value) return portus::chain_http_refusal(ChainError::invalid_argument);
    Lock lock(mutex_);
    if (!serving()) return portus::chain_http_refusal(ChainError::unavailable);
    ChainHostOutput out;
    const portus::ChainDestination to = open_slot();
    const auto error = host_->read(kScreen, *request.value, to, now(), out);
    carry(std::move(out));
    if (error) {
        slots_.erase(to.connection);
        return portus::chain_http_refusal(*error);
    }
    return wait(lock, to);
}

ChainHttpAnswer ReviewChains::cancel(std::string_view chain, std::string_view call, std::string_view body) {
    const auto request = portus::parse_chain_http_cancel(chain, call, body);
    if (!request.value) return portus::chain_http_refusal(ChainError::invalid_argument);
    const std::lock_guard lock(mutex_);
    if (!serving()) return portus::chain_http_refusal(ChainError::unavailable);
    ChainHostOutput out;
    const portus::ChainHost::CancelResult result = host_->cancel(kScreen, *request.value, now(), out);
    carry(std::move(out));
    return result.error ? portus::chain_http_refusal(*result.error) : portus::chain_http_cancel_answer(result.reply);
}

std::optional<std::string> ReviewChains::current(const std::string& local_pr_id) {
    const std::lock_guard lock(mutex_);
    for (const Follower& follower : followers_ | std::views::reverse)
        if (follower.local_pr_id == local_pr_id) return follower.key.chain;
    return std::nullopt;
}

// ---- the pages' WebSockets ----

std::uint64_t ReviewChains::connect(ScreenPort port) {
    const std::lock_guard lock(mutex_);
    const std::uint64_t id = next_slot_++;
    screens_.emplace(id, Screen{std::move(port), {}});
    return id;
}

void ReviewChains::disconnect(std::uint64_t screen) {
    const std::lock_guard lock(mutex_);
    if (screens_.erase(screen) != 0 && host_) host_->drop_connection(screen);
}

void ReviewChains::end_screen(std::uint64_t id) {
    const auto screen = screens_.find(id);
    screen->second.port.end();
    screens_.erase(screen);
    if (host_) host_->drop_connection(id);
}

void ReviewChains::message(std::uint64_t screen, std::string_view text) {
    const portus::ChainScreenMessage message = portus::parse_chain_screen_message(text);
    if (message.kind == portus::ChainScreenMessage::Kind::other) return;
    const std::lock_guard lock(mutex_);
    const auto found = screens_.find(screen);
    if (stopped_ || found == screens_.end()) return;
    if (message.kind == portus::ChainScreenMessage::Kind::broken || found->second.requests.contains(message.request_id)) {
        end_screen(screen);
        return;
    }
    if (message.kind == portus::ChainScreenMessage::Kind::refused) {
        portus::ChainNotice notice = portus::chain_notice(ChainError::invalid_argument);
        notice.message = message.problem;
        found->second.port.send(portus::chain_screen_error(message.request_id, notice));
        return;
    }
    if (!serving()) {
        found->second.port.send(portus::chain_screen_error(message.request_id, portus::chain_notice(ChainError::unavailable)));
        return;
    }
    screen_request(screen, found->second, message);
}

void ReviewChains::screen_request(std::uint64_t id, Screen& screen, const portus::ChainScreenMessage& message) {
    ChainHostOutput out;
    if (const auto* cancel = std::get_if<portus::CancelChainRequest>(&message.request)) {
        const portus::ChainHost::CancelResult result = host_->cancel(kScreen, *cancel, now(), out);
        screen.port.send(result.error ? portus::chain_screen_error(message.request_id, portus::chain_notice(*result.error))
                                      : portus::chain_screen_cancel_answer(message.request_id, result.reply));
        carry(std::move(out));
        return;
    }
    const portus::ChainDestination to{id, message.request_id, portus::ChainEncoding::json, false};
    screen.requests.insert(message.request_id);
    if (const auto error = host_->read(kScreen, std::get<portus::ReadChainRequest>(message.request), to, now(), out)) {
        screen.requests.erase(message.request_id);
        screen.port.send(portus::chain_screen_error(message.request_id, portus::chain_notice(*error)));
    }
    carry(std::move(out));
    wake_.notify_all(); // a push may be due before the thread would look again
}

portus::ChainDestination ReviewChains::open_slot() {
    const std::uint64_t slot = next_slot_++;
    slots_.emplace(slot, std::nullopt);
    return {slot, 1, portus::ChainEncoding::json, true};
}

ChainHttpAnswer ReviewChains::wait(Lock& lock, const portus::ChainDestination& to) {
    wake_.notify_all(); // the ledger's thread may be asleep past this request's time
    answered_.wait_for(lock, std::chrono::milliseconds(portus::kChainMaxWaitMs + kAnswerMarginMs),
                       [&] { return stopped_ || slots_.at(to.connection).has_value(); });
    std::optional<ChainHttpAnswer> answer = std::move(slots_.at(to.connection));
    slots_.erase(to.connection);
    if (answer) return std::move(*answer);
    host_->drop_connection(to.connection);
    return portus::chain_http_refusal(ChainError::unavailable);
}

// ---- the ledger ----

void ReviewChains::carry(ChainHostOutput out) {
    for (;;) {
        for (const portus::ChainOutgoing& frame : out.frames) deliver(frame);
        for (const portus::ChainDestination& to : out.released)
            if (const auto screen = screens_.find(to.connection); screen != screens_.end()) screen->second.requests.erase(to.request_id);
        for (const ChainKey& key : out.forget) {
            store_.forget(key);
            known_.erase(key);
        }
        if (out.save.empty()) return;
        ChainHostOutput next;
        for (const ChainKey& key : out.save) save(key, next);
        out = std::move(next);
    }
}

void ReviewChains::deliver(const portus::ChainOutgoing& frame) {
    if (const auto screen = screens_.find(frame.to.connection); screen != screens_.end()) {
        screen->second.port.send(portus::chain_screen_message(frame));
        return;
    }
    const auto slot = slots_.find(frame.to.connection);
    if (slot == slots_.end() || slot->second) return;
    slot->second = portus::chain_http_answer(frame);
    answered_.notify_all();
}

void ReviewChains::save(const ChainKey& key, ChainHostOutput& out) {
    const auto record = host_->record(key);
    if (!record) return;
    // Until its end a chain is kept by its facts, which are in the DB before they come here.
    if (record->finished_at_ms) store_.finish(*record);
    host_->saved(key, record->envelope.seq, now(), out);
}

void ReviewChains::follow(Follower follower, std::int64_t up_to_ms) {
    portus::ChainTree* tree = host_->tree(follower.key);
    if (tree == nullptr) return;
    for (const ReviewFact& fact : journal_.of_job(follower.job_id)) {
        follower.review.apply(*tree, fact);
        follower.seq = fact.seq;
        if (const Json* id = js::get(js::get(&fact.body, "data"), "localPrId"); js::is_string(id)) follower.local_pr_id = id->get<std::string>();
    }
    ChainHostOutput out;
    host_->flush(follower.key, up_to_ms, out);
    followers_.push_back(std::move(follower));
    carry(std::move(out));
    drop_finished();
}

void ReviewChains::read_journal() {
    const std::vector<ReviewFact> facts = journal_.after(journal_seq_);
    for (Follower& follower : followers_) {
        bool changed = false;
        for (const ReviewFact& fact : facts) {
            if (fact.job_id != follower.job_id || fact.seq <= follower.seq) continue;
            if (portus::ChainTree* tree = host_->tree(follower.key)) follower.review.apply(*tree, fact);
            follower.seq = fact.seq;
            follower.silent_checks = 0;
            changed = true;
        }
        if (!changed) continue;
        ChainHostOutput out;
        host_->flush(follower.key, now(), out);
        carry(std::move(out));
    }
    if (!facts.empty()) journal_seq_ = facts.back().seq;
    adopt_new_reviews(facts);
}

void ReviewChains::adopt_new_reviews(const std::vector<ReviewFact>& facts) {
    for (const ReviewFact& fact : facts)
        if (js::equals(js::get(&fact.body, "type"), fact_type::queued)) unclaimed_.push_back(fact.job_id);
    if (!starting_.empty()) return;
    for (const std::string& job_id : std::exchange(unclaimed_, {})) {
        // As many as a page could start: one that is not followed is still in the PR's record.
        if (host_->active() >= portus::ChainHostOptions{}.max_active_per_service) return;
        adopt(job_id);
    }
}

void ReviewChains::adopt(const std::string& job_id) {
    if (std::ranges::any_of(followers_, [&](const Follower& follower) { return follower.job_id == job_id; })) return;
    if (store_.has_job(job_id)) return; // its chain is already over
    StoredChain chain;
    chain.key = {kScreen.service, cli::new_random_uuid(), "1"};
    chain.job_id = job_id;
    chain.context.chain = chain.key.chain;
    chain.context.call = chain.key.call;
    chain.accepted_at = now();
    chain.digest = portus::chain_request_digest(kReviewOperation, 1, portus::Json::object());
    ChainHostOutput out;
    const portus::ChainAdmission admission =
        host_->accept(kScreen, review_operation(), chain.context, chain.digest, {0, 0, portus::ChainEncoding::json, true}, chain.accepted_at, out);
    if (admission.kind != portus::ChainAdmission::Kind::started) return;
    known_.insert(chain.key);
    store_.add(chain);
    carry(std::move(out));
    follow({chain.key, job_id, {}, {}}, now());
}

void ReviewChains::drop_finished() {
    std::erase_if(followers_, [this](const Follower& follower) {
        const portus::ChainTree* tree = host_->tree(follower.key);
        return tree == nullptr || tree->finished();
    });
}

void ReviewChains::look_for_silent_jobs() {
    if (!options_.is_over) return;
    for (Follower& follower : followers_) {
        if (!options_.is_over(follower.job_id)) follower.silent_checks = 0;
        // The worker ended after it settled the job and before it wrote how the review ended.
        else if (++follower.silent_checks == kSilentChecks) journal_.add(follower.job_id, {{"type", fact_type::failed}});
    }
}

void ReviewChains::pass() {
    read_journal();
    ChainHostOutput out;
    host_->poll(now(), out);
    carry(std::move(out));
    drop_finished();
    if (now() >= next_check_) {
        next_check_ = now() + kSilenceCheckMs;
        look_for_silent_jobs();
    }
    if (now() >= next_sweep_) {
        next_sweep_ = now() + kSweepMs;
        journal_.forget_quiet_since(now() - kKeepFactsMs);
    }
}

void ReviewChains::run() {
    Lock lock(mutex_);
    while (!stopped_) {
        if (!host_ && !take_over()) {
            wake_.wait_for(lock, kOwnerInterval);
            continue;
        }
        try {
            pass();
            problem_.clear();
        } catch (const std::exception& error) {
            report(error.what()); // the DB is read again at the next pass
        }
        std::chrono::milliseconds pause = kJournalInterval;
        if (const auto due = host_->next_due()) pause = std::clamp(std::chrono::milliseconds(*due - now()), std::chrono::milliseconds(1), pause);
        wake_.wait_for(lock, pause);
    }
}

} // namespace revisor::chain
