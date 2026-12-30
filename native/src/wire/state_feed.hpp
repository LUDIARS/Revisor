// Domain: service-link
// @spec サービス間の接続
// How a service learns that the pull requests changed: it asks for what is after the position it knows, and the answer
// comes when something is, or after a while without a change. Revisor keeps no list of who listens and resends nothing;
// what changed is read with the reads. A position tells only that there is something to read.
#pragma once

#include "wire/contract.hpp"

#include <portus/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace revisor::wire {

/** Texts that change with what they stand for. Compared for equality only, and never sent. */
struct StateMark {
    /** The records of the pull requests and the repositories. */
    std::string records;
    /** What the server decides them with: it changes how a record reads without a change of the record. */
    std::string rules;
    bool operator==(const StateMark&) const = default;
};

struct StateFeedTimes {
    /** Without a change, this long until the answer; a wire that is quiet for longer is taken for a broken one. */
    std::chrono::milliseconds longest{10000};
    std::chrono::milliseconds look_every{500};
};

/** Thread-safety: thread-safe. */
class StateFeed {
public:
    struct Answer {
        std::string epoch;
        std::int64_t position = 0;
        /** Everything is to be read anew: the caller's position is not of this server, or the rules changed since. */
        bool resync = false;
    };

    /** `mark` is called from the threads that wait, one at a time, and may throw. The epoch is new for each feed. */
    StateFeed(std::function<StateMark()> mark, StateFeedTimes times);

    /** `epoch` and `position` as an earlier answer gave them, or neither. Throws Refused(Busy) once closed. */
    Answer wait(const std::optional<std::string>& epoch, std::int64_t position);
    /** Ends the waits, and refuses further ones. */
    void close();

private:
    void look();

    const std::function<StateMark()> mark_;
    const StateFeedTimes times_;
    const std::string epoch_;
    std::mutex mutex_;
    std::condition_variable closing_;
    bool closed_ = false;
    std::optional<StateMark> seen_;
    std::int64_t position_ = 0;
    /** Where the rules changed last. */
    std::int64_t rules_position_ = 0;
};

/** The answer of state.wait to its params. Refuses what does not fit. */
portus::Json wait_for_change(StateFeed& feed, const portus::Json& params);

/** state.wait. `feed` and `crew` outlive the operation. */
celeritas::Operation state_wait_operation(StateFeed& feed, Crew& crew, const Log& log);

/** How many may wait at once: the threads that `crew` needs. */
inline constexpr std::size_t kStateWaits = 4;

} // namespace revisor::wire
