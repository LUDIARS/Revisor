// Domain: service-link
// The rules and the tests in force now, for the reads and for state.wait.
#pragma once

#include "wire/reads.hpp"
#include "wire/state_feed.hpp"

#include "lapilli/json.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace revisor::wire {

/** Thread-safety: thread-safe. The functions outlive it, are called one at a time, and may throw. */
class BasisSource {
public:
    struct Sources {
        std::function<lapilli::Json()> settings;
        /** Changes with every write to the pull requests and the repositories; null when the store has none. */
        std::function<lapilli::Json()> records_version;
        /** The registered repositories, as stored. */
        std::function<lapilli::Json()> repositories;
    };

    explicit BasisSource(Sources sources) : sources_(std::move(sources)) {}

    BasisOf in_force();
    /** Throws std::runtime_error when the store has no version. */
    StateMark mark();

private:
    /** The version of the tests of each repository. */
    using Tests = std::map<std::string, std::string>;
    std::shared_ptr<const Tests> tests(const lapilli::Json& version);

    const Sources sources_;
    std::mutex mutex_;
    lapilli::Json read_at_;
    std::shared_ptr<const Tests> tests_;
};

} // namespace revisor::wire
