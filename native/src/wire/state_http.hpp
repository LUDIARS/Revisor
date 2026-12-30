// Domain: service-link
// @spec 同じ PC だけの、状態を読む口
// state.wait and local-pr.list over the loopback HTTP API, for the worker of Concordia on this machine: it needs neither
// a registration nor a key. The answers are those of the operations. There is nothing to write here.
#pragma once

#include "server/request_handler.hpp"
#include "wire/contract.hpp"
#include "wire/reads.hpp"
#include "wire/state_feed.hpp"

#include <functional>
#include <mutex>
#include <string_view>

namespace revisor::wire {

/** Thread-safety: thread-safe. */
class StateHttp {
public:
    /** As in LinkHostOptions. */
    struct Options {
        ReadSources reads;
        std::function<StateMark()> state_mark;
        Log log;
        StateFeedTimes times{};
    };
    explicit StateHttp(Options options);

    /** What the router calls; outlived by this. */
    server::StatePort port();
    /** Ends the waits, and refuses further ones. */
    void close() { feed_.close(); }

private:
    server::JsonAnswer wait(std::string_view query);
    server::JsonAnswer list(std::string_view query);
    server::JsonAnswer answer(const std::function<portus::Json()>& read);

    const ReadSources reads_;
    const Log log_;
    StateFeed feed_;
    std::mutex mutex_;
    std::size_t waiting_ = 0;
};

} // namespace revisor::wire
