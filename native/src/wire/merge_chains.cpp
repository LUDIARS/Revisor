// Domain: service-link
#include "wire/merge_chains.hpp"

#include "common/failure_code.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/human_decision.hpp"
#include "wire/params.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <utility>

namespace revisor::wire {

using merge::MergeStep;
using portus::ChainProblem;
using portus::ChainTree;
using portus::Json;
using portus::UnitEffect;
using Record = lapilli::Json;

namespace {

struct Step {
    const char* name;
    bool required;
    /** What a success leaves outside this process, or in the state DB. */
    UnitEffect effect;
    /** `error.kind` of a failure without a code. */
    const char* failure;
};

/** Indexed by MergeStep. Each waits for the one before it, the two optional ones for "settle". */
constexpr std::array<Step, 8> kSteps{{
    {"turn", true, UnitEffect::none, "interrupted"},
    {"prepare", true, UnitEffect::none, "git-unavailable"},
    {"reland", true, UnitEffect::none, "git-unavailable"},
    {"security", true, UnitEffect::none, "scan-failed"},
    {"publish", true, UnitEffect::committed, "push-rejected"},
    {"settle", true, UnitEffect::committed, "store-failed"},
    {"checkout-sync", false, UnitEffect::committed, "checkout-dirty"},
    {"announce", false, UnitEffect::committed, "notice-failed"},
}};

constexpr std::size_t index_of(MergeStep step) { return static_cast<std::size_t>(step); }
constexpr std::size_t kPublish = index_of(MergeStep::Publish);
constexpr std::size_t kFirstOptional = index_of(MergeStep::CheckoutSync);

struct Kind {
    std::string_view code;
    const char* kind;
    bool retryable;
};
constexpr std::array<Kind, 12> kKinds{{
    {failure_code::gate_not_passed, "gate-not-passed", false},
    {failure_code::head_changed, "head-changed", false},
    {failure_code::pr_not_open, "pr-not-open", false},
    {failure_code::pr_already_merged, "pr-already-merged", false},
    {failure_code::publication_busy, "publication-busy", true},
    {failure_code::message_blocked, "message-blocked", false},
    {failure_code::merge_conflict, "merge-conflict", false},
    {failure_code::stale_review, "stale-review", false},
    {failure_code::security_blocked, "security-blocked", false},
    {failure_code::scan_failed, "scan-failed", true},
    {failure_code::base_moved, "base-moved", true},
    {failure_code::push_rejected, "push-rejected", true},
}};

ChainProblem problem_of(std::size_t step, const std::string& code) {
    const auto known = std::ranges::find(kKinds, std::string_view(code), &Kind::code);
    if (known != kKinds.end()) return {known->kind, known->retryable, std::nullopt};
    return {kSteps[step].failure, true, std::nullopt};
}

/** What the caller learns of the pull request. */
Json data_of(const Record& record) {
    Json out = Json::object();
    const auto put = [&](const char* name, const char* member) {
        if (const Record* value = js::get(&record, member); !js::nullish(value)) out.set(name, to_wire(*value));
    };
    put("localPrId", "id");
    put("number", "number");
    put("prStatus", "status");
    put("checkStatus", "checkStatus");
    put("mergeCommitSha", "mergeCommitSha");
    put("publication", "publication");
    return out;
}

bool is_sha(const std::string& text) {
    return (text.size() == 40 || text.size() == 64)
        && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

} // namespace

struct MergeChains::Order {
    std::string local_pr_id;
    std::string head_sha;
    bool defer_push = false;

    static Order read(const Json& params) {
        known_members(params, {"ctx", "localPrId", "headSha", "deferPush", "bypassReason"});
        if (params.find("bypassReason") != nullptr) throw Refused(ErrorCode::Forbidden, false, "bypassReason is for the CLI alone");
        Order out{required_text(params, "localPrId", 96), required_text(params, "headSha", 64), flag(params, "deferPush")};
        if (!is_sha(out.head_sha)) refuse_params("headSha is not valid");
        return out;
    }
};

/** One merge and its place in the tree. The functions of MergeProgress run on the runner's thread. */
class MergeChains::Job : public merge::MergeProgress {
public:
    const portus::ChainKey key;
    const Order order;
    const std::chrono::steady_clock::time_point accepted = std::chrono::steady_clock::now();
    /** Under the mutex of the chains. */
    bool given_up = false;

    Job(MergeChains& chains, portus::ChainKey key, Order order) : key(std::move(key)), order(std::move(order)), chains_(chains) {}

    /** Builds the whole tree. False when the gate stays shut. */
    bool open(const std::optional<ChainProblem>& shut) {
        advance([&](ChainTree& tree, std::int64_t now) {
            (void)tree.start(tree.call(), now);
            const std::string gate = add(tree, {"gate", true, UnitEffect::none, ""}, {}, now);
            for (std::size_t i = 0; i < kSteps.size(); ++i) {
                const std::string& after = i == 0 ? gate : units_[i >= kFirstOptional ? index_of(MergeStep::Settle) : i - 1];
                units_[i] = add(tree, kSteps[i], after, now);
            }
            (void)tree.start(gate, now);
            if (shut) {
                (void)tree.fail(gate, *shut, UnitEffect::none, now);
            } else {
                (void)tree.set_result(gate, Json::object({{"headSha", order.head_sha}, {"bypass", false}}));
                (void)tree.finish(gate, now, UnitEffect::none);
                (void)tree.start(units_[0], now);
            }
            (void)tree.finish(tree.call(), now);
        });
        return !shut;
    }

    bool entered() override {
        {
            const std::lock_guard lock(chains_.mutex_);
            if (given_up) return false;
            std::erase_if(chains_.waiting_, [this](const JobPtr& job) { return job.get() == this; });
        }
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - accepted);
        passed(MergeStep::Turn, {{"waitedMs", waited.count()}});
        return true;
    }

    void passed(MergeStep step, const Record& result) override {
        if (index_of(step) != current_) return; // the second round after a moved base
        UnitEffect effect = kSteps[current_].effect;
        if (step == MergeStep::Publish && js::equals(js::get(&result, "publication"), "deferred")) effect = UnitEffect::none;
        advance([&](ChainTree& tree, std::int64_t now) {
            (void)tree.set_result(units_[current_], to_wire(result));
            (void)tree.finish(units_[current_], now, effect);
            next(tree, now);
        });
    }

    void missed(MergeStep step) override {
        if (index_of(step) != current_) return;
        advance([&](ChainTree& tree, std::int64_t now) {
            (void)tree.fail(units_[current_], problem_of(current_, {}), UnitEffect::none, now);
            next(tree, now);
        });
    }

    void publish_failed(merge::PublishEffect effect) override {
        effect_ = effect == merge::PublishEffect::None ? UnitEffect::none
            : effect == merge::PublishEffect::Committed ? UnitEffect::committed : UnitEffect::unknown;
    }

    void succeed(const Record& record) {
        advance([&](ChainTree& tree, std::int64_t now) {
            (void)tree.set_data(data_of(record), now);
            close_optional(tree, now);
        });
    }

    /** `code` is one of failure_code.hpp, or empty. */
    void fail(const std::string& code, const Record& record) {
        advance([&](ChainTree& tree, std::int64_t now) {
            if (record.is_object()) (void)tree.set_data(data_of(record), now);
            if (current_ < kFirstOptional) (void)tree.fail(units_[current_], problem_of(current_, code), current_ == kPublish ? effect_ : UnitEffect::none, now);
            else close_optional(tree, now);
        });
    }

    /** Before its turn, by the watcher or at the end. */
    void give_up(const ChainProblem& problem) {
        advance([&](ChainTree& tree, std::int64_t now) { (void)tree.fail(units_[0], problem, UnitEffect::none, now); });
    }

private:
    void advance(const std::function<void(ChainTree& tree, std::int64_t now)>& act) { (void)chains_.advance_(key, act); }

    static std::string add(ChainTree& tree, const Step& step, const std::string& after, std::int64_t now) {
        portus::UnitSpec spec;
        spec.name = step.name;
        spec.after = after;
        spec.required = step.required;
        return tree.add(tree.call(), spec, now).unit;
    }

    void next(ChainTree& tree, std::int64_t now) {
        if (++current_ < kSteps.size()) (void)tree.start(units_[current_], now);
    }

    /** The base has the merge: what is left of the optional steps did not happen. */
    void close_optional(ChainTree& tree, std::int64_t now) {
        while (current_ >= kFirstOptional && current_ < kSteps.size()) {
            (void)tree.fail(units_[current_], {"interrupted", false, std::nullopt}, UnitEffect::unknown, now);
            next(tree, now);
        }
    }

    MergeChains& chains_;
    std::array<std::string, kSteps.size()> units_;
    std::size_t current_ = 0;
    UnitEffect effect_ = UnitEffect::unknown;
};

MergeChains::MergeChains(MergeSources sources, Log log, std::chrono::milliseconds turn_limit)
    : sources_(std::move(sources)), log_(std::move(log)), turn_limit_(turn_limit) {}

portus::ChainOperation MergeChains::declaration() {
    portus::ChainOperation out;
    out.operation = static_cast<std::uint16_t>(OperationNumber::LocalPrMerge);
    out.contract_version = kContractVersion;
    out.root_name = "local-pr-merge";
    out.wait_ms = 1'000;
    out.timeout_ms = 4'500'000;
    out.retain_ms = 86'400'000;
    out.durable = true;
    out.required_units = kSteps.size() + 2;
    out.required_depth = 2;
    return out;
}

celeritas::ChainEntrance MergeChains::entrance() {
    return {.declaration = declaration(),
            .errors = contract_errors(),
            .check = [this](const celeritas::Request& request) { return check(request); },
            .begin = [this](const portus::ChainKey& key, const celeritas::Request& request) { begin(key, request); }};
}

void MergeChains::start(celeritas::ChainService::Advance advance) {
    advance_ = std::move(advance);
    runner_ = std::thread([this] { run(); });
    watcher_ = std::thread([this] { watch(); });
}

void MergeChains::close() {
    std::vector<JobPtr> waiting;
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
        queue_.clear();
        waiting.swap(waiting_);
        for (const JobPtr& job : waiting) job->given_up = true;
    }
    wake_.notify_all();
    for (const JobPtr& job : waiting) job->give_up({"interrupted", true, std::nullopt});
}

void MergeChains::stop() {
    close();
    if (runner_.joinable()) runner_.join();
    if (watcher_.joinable()) watcher_.join();
}

std::optional<celeritas::Refusal> MergeChains::check(const celeritas::Request& request) {
    try {
        if (request.caller.service != "concordia") throw Refused(ErrorCode::Forbidden, false, "the service is not a caller of this operation");
        const Order order = Order::read(request.params);
        // The same request again: the ledger answers with the chain, whatever has become of the pull request since.
        if (is_known(request, advance_)) return std::nullopt;
        const Record record = sources_.pull_request(order.local_pr_id);
        if (!record.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
        if (text_of(record, "status") == "merged") throw Refused(ErrorCode::PrAlreadyMerged, false, "the pull request is merged");
        if (text_of(record, "status") != "open") throw Refused(ErrorCode::PrNotOpen, false, "the pull request is not open");
        if (text_of(record, "headSha") != order.head_sha) throw Refused(ErrorCode::StaleReview, false, "the pull request has another head");
        const std::lock_guard lock(mutex_);
        if (stopped_) return celeritas::Refusal{.code = contract_errors().unavailable, .retryable = true, .message = "the server is stopping"};
        if (busy_.contains(order.local_pr_id) || sources_.merging(order.local_pr_id)) {
            throw Refused(ErrorCode::MergeInProgress, false, "a merge of the pull request is running");
        }
        return std::nullopt;
    } catch (const Refused& refused) {
        return to_refusal(refused);
    }
}

void MergeChains::begin(const portus::ChainKey& key, const celeritas::Request& request) {
    const auto job = std::make_shared<Job>(*this, key, Order::read(request.params));
    const Record record = sources_.pull_request(job->order.local_pr_id);
    const Record approved = logic::approved_pull_request_for_manual_merge(&record);
    std::optional<ChainProblem> shut;
    if (text_of(approved, "checkStatus") != "test_ok") shut = ChainProblem{"gate-not-passed", false, std::nullopt};
    {
        const std::lock_guard lock(mutex_);
        if (!shut && stopped_) shut = ChainProblem{"interrupted", true, std::nullopt};
        // Two requests at the same moment both pass the check.
        if (!shut && !busy_.insert(job->order.local_pr_id).second) shut = ChainProblem{"merge-in-progress", false, std::nullopt};
    }
    if (!job->open(shut)) return;
    {
        const std::lock_guard lock(mutex_);
        if (!stopped_) {
            queue_.push_back(job);
            waiting_.push_back(job);
            wake_.notify_all();
            return;
        }
    }
    job->give_up({"interrupted", true, std::nullopt});
}

void MergeChains::release(const JobPtr& job) {
    const std::lock_guard lock(mutex_);
    std::erase(waiting_, job);
    busy_.erase(job->order.local_pr_id);
}

void MergeChains::run() {
    for (;;) {
        JobPtr job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopped_ || !queue_.empty(); });
            if (stopped_) return;
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        run(job);
    }
}

void MergeChains::run(const JobPtr& job) {
    Record options = Record::object();
    options["headSha"] = job->order.head_sha;
    options["deferPush"] = job->order.defer_push;
    std::string code;
    try {
        const Record merged = sources_.merge(job->order.local_pr_id, options, *job);
        release(job);
        job->succeed(merged);
        return;
    } catch (const js::ThrownError& error) {
        code = error.code();
        if (code.empty()) log_("Revisor service link: a merge failed: " + std::string(error.what()));
    } catch (const std::exception& error) {
        log_("Revisor service link: a merge failed: " + std::string(error.what()));
    }
    bool given_up = false;
    {
        const std::lock_guard lock(mutex_);
        given_up = job->given_up;
    }
    Record record;
    try {
        record = sources_.pull_request(job->order.local_pr_id);
    } catch (const std::exception& error) {
        log_("Revisor service link: a failed merge cannot be read back: " + std::string(error.what()));
    }
    release(job);
    if (!given_up) job->fail(code, record);
}

void MergeChains::watch() {
    std::unique_lock lock(mutex_);
    while (!stopped_) {
        // In the order they were accepted.
        if (waiting_.empty()) {
            wake_.wait(lock);
            continue;
        }
        const JobPtr job = waiting_.front();
        const auto due = job->accepted + turn_limit_;
        if (std::chrono::steady_clock::now() < due) {
            wake_.wait_until(lock, due);
            continue;
        }
        job->given_up = true;
        std::erase(waiting_, job);
        std::erase(queue_, job);
        busy_.erase(job->order.local_pr_id);
        lock.unlock();
        job->give_up({"publication-busy", true, std::nullopt});
        lock.lock();
    }
}

} // namespace revisor::wire
