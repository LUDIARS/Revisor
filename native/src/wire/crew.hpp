// Domain: service-link
// A few threads for the work of requests that may wait: for a lock, for git, for another service.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace revisor::wire {

/** Thread-safety: thread-safe. */
class Crew {
public:
    explicit Crew(std::size_t threads);
    ~Crew() { stop(); }
    Crew(const Crew&) = delete;
    Crew& operator=(const Crew&) = delete;

    /** `work` must not throw. Dropped when the crew has stopped. */
    void post(std::function<void()> work);
    /** Drops what has not begun and takes no more. Does not wait. */
    void close();
    /** Closes, and waits for what runs. May be called again. */
    void stop();

private:
    void run();

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> queue_;
    bool stopped_ = false;
    std::vector<std::thread> threads_;
};

} // namespace revisor::wire
