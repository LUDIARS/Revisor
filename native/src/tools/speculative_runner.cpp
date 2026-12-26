// Domain: runtime-execution
#include "tools/speculative_runner.hpp"

#include "worker/speculative_contract.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>

namespace revisor::tools {
namespace {
using namespace std::chrono_literals;
using lapilli::Json;
using Clock = std::chrono::steady_clock;
std::atomic<bool> stopping{false};
extern "C" void request_stop(int) { stopping.store(true); }

// The input plan may live on a slow disk. Emit uncertainty without waiting for Git,
// a lease, another PR or an LLM. The terminal message can never grant publication.
class Response {
public:
    Response() : timer_([this] {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_until(lock, start_ + 850ms, [this] { return sent_; })) {
            write(Json::object());
        }
    }) {}
    ~Response() {
        send(Json::object());
        timer_.join();
    }
    void send(const Json& result) {
        std::lock_guard lock(mutex_);
        if (!sent_) write(result);
    }
private:
    void write(Json event) {
        const auto elapsed = Clock::now() - start_;
        if (event.empty() || elapsed >= 850ms) {
            event = Json{{"state", "pending"}, {"prediction", "uncertain"}, {"publishable", false},
                         {"reason", elapsed >= 850ms ? "decision_deadline" : "no_new_execution"}};
        }
        event["decisionMs"] = std::chrono::duration<double, std::milli>(elapsed).count();
        std::cout << lapilli::json::stringify(event) << std::endl;
        sent_ = true;
        changed_.notify_one();
    }
    Clock::time_point start_ = Clock::now();
    std::mutex mutex_;
    std::condition_variable changed_;
    bool sent_ = false;
    std::thread timer_;
};
} // namespace

int speculative_command(const std::string& path, const worker::PlanRunOptions& options, const std::string& pool,
                        const std::string& ticket, const std::string& seal) {
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    auto run = options;
    run.cancel = &stopping;
    Response response;
    worker::Speculation request{pool, worker::speculative::read(ticket), Json(nullptr)};
    if (!seal.empty()) request.seal = worker::speculative::read(seal);
    const Json result = worker::run_speculative(worker::speculative::read(path), run, request,
                                                [&](const Json& event) { response.send(event); });
    response.send(Json::object());
    std::cout << lapilli::json::stringify(result) << std::endl;
    const auto& state = result.at("verification");
    if (state == "passed") return 0;
    if (state == "awaiting_seal" || state == "queued" || state == "running" || state == "duplicate_pending") return 3;
    return 2;
}

} // namespace revisor::tools
