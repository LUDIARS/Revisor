// Domain: review-plan
// run_side_by_side (worker/review_runner.hpp): both analyses run at the same time, and an error of one
// does not leave the other running.
#include "worker/review_runner.hpp"

#include "lapilli/test/check.hpp"

#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

using revisor::worker::run_side_by_side;
using namespace std::chrono_literals;

LAPILLI_TEST("the two pieces of work are under way at the same time") {
    std::promise<void> first;
    std::promise<void> second;
    bool first_saw = false;
    bool second_saw = false;
    run_side_by_side(
        [&] {
            first.set_value();
            first_saw = second.get_future().wait_for(10s) == std::future_status::ready;
        },
        [&] {
            second.set_value();
            second_saw = first.get_future().wait_for(10s) == std::future_status::ready;
        });
    LAPILLI_CHECK(first_saw);
    LAPILLI_CHECK(second_saw);
}

LAPILLI_TEST("the first error comes out after both ended") {
    bool ended = false;
    std::string message;
    try {
        run_side_by_side([] { throw std::runtime_error("initial"); },
                         [&] {
                             std::this_thread::sleep_for(50ms);
                             ended = true;
                             throw std::runtime_error("base");
                         });
    } catch (const std::exception& error) {
        message = error.what();
    }
    LAPILLI_CHECK(ended);
    LAPILLI_CHECK(message == "initial");
}
