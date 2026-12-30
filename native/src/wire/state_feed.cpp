// Domain: service-link
#include "wire/state_feed.hpp"

#include "wire/params.hpp"

#include "lapilli/crypto.hpp"

#include <algorithm>
#include <utility>

namespace revisor::wire {
namespace {

using portus::Json;

constexpr std::size_t kMaxEpoch = 64;
constexpr std::int64_t kMaxPosition = 9007199254740991;

} // namespace

StateFeed::StateFeed(std::function<StateMark()> mark, StateFeedTimes times)
    : mark_(std::move(mark)), times_(times), epoch_(lapilli::crypto::base64url_encode(lapilli::crypto::random_bytes(16))) {}

void StateFeed::look() {
    StateMark now = mark_();
    if (seen_ == now) return;
    ++position_;
    if (!seen_ || seen_->rules != now.rules) rules_position_ = position_;
    seen_ = std::move(now);
}

StateFeed::Answer StateFeed::wait(const std::optional<std::string>& epoch, std::int64_t position) {
    const auto until = std::chrono::steady_clock::now() + times_.longest;
    std::unique_lock lock(mutex_);
    for (;;) {
        if (closed_) throw Refused(ErrorCode::Busy, true, "the server is stopping");
        look();
        if (!epoch || *epoch != epoch_ || position > position_) return {epoch_, position_, true};
        const auto now = std::chrono::steady_clock::now();
        if (position < position_ || now >= until) return {epoch_, position_, position < rules_position_};
        closing_.wait_until(lock, std::min(until, now + times_.look_every), [this] { return closed_; });
    }
}

void StateFeed::close() {
    {
        const std::lock_guard lock(mutex_);
        closed_ = true;
    }
    closing_.notify_all();
}

celeritas::Operation state_wait_operation(StateFeed& feed, Crew& crew, const Log& log) {
    return single_call({.number = OperationNumber::StateWait,
                        .callers = {"concordia"},
                        .workers = true,
                        .at_once = kStateWaits,
                        .answer =
                            [&feed](const Json& params) {
                                known_members(params, {"epoch", "position"});
                                const auto epoch = optional_text(params, "epoch", kMaxEpoch);
                                const auto position = optional_integer(params, "position", 1, kMaxPosition);
                                if (epoch.has_value() != position.has_value()) refuse_params("give epoch and position, or neither");
                                const StateFeed::Answer answer = feed.wait(epoch, position.value_or(0));
                                return Json::object({{"epoch", answer.epoch}, {"position", answer.position}, {"resync", answer.resync}});
                            },
                        .crew = &crew},
                       log);
}

} // namespace revisor::wire
