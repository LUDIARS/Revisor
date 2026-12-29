// Domain: service-link
#include "wire/crew.hpp"

#include <utility>

namespace revisor::wire {

Crew::Crew(std::size_t threads) {
    threads_.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i) threads_.emplace_back([this] { run(); });
}

void Crew::post(std::function<void()> work) {
    {
        const std::lock_guard lock(mutex_);
        if (stopped_) return;
        queue_.push_back(std::move(work));
    }
    wake_.notify_one();
}

void Crew::close() {
    std::deque<std::function<void()>> dropped;
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
        dropped.swap(queue_);
    }
    wake_.notify_all();
}

void Crew::stop() {
    close();
    for (std::thread& thread : threads_) {
        if (thread.joinable()) thread.join();
    }
}

void Crew::run() {
    for (;;) {
        std::function<void()> work;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopped_ || !queue_.empty(); });
            if (stopped_) return;
            work = std::move(queue_.front());
            queue_.pop_front();
        }
        work();
    }
}

} // namespace revisor::wire
