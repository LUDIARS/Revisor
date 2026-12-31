// Domain: service-link
#include "wire/state_http.hpp"

#include "common/failure_code.hpp"
#include "common/numbers.hpp"
#include "wire/params.hpp"

#include "lapilli/json.hpp"
#include "lapilli/url.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

namespace revisor::wire {
namespace {

using portus::Json;

/** Digits alone; the range is the operation's to check. */
Json whole_number(const std::string& name, const std::string& text) {
    const bool digits = !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
    const auto value = digits ? js::parse_leading_integer<std::int64_t>(text) : std::nullopt;
    if (!value) refuse_params(name + " must be a whole number");
    return *value;
}

/** The query as the params of the operation, whose `numbers` are whole numbers and whose other members are texts. */
Json params_of(std::string_view query, std::initializer_list<std::string_view> numbers) {
    Json out = Json::object();
    for (const auto& [name, value] : lapilli::url::parse_query(query)) {
        if (out.find(name) != nullptr) refuse_params("a member is given twice");
        out.set(name, std::ranges::find(numbers, std::string_view(name)) == numbers.end() ? Json(value) : whole_number(name, value));
    }
    return out;
}

server::JsonAnswer failed(int status, const char* message, const char* code) {
    lapilli::Json body{{"error", message}};
    if (code != nullptr) body["code"] = code;
    return {status, lapilli::json::stringify(body)};
}

} // namespace

StateHttp::StateHttp(Options options)
    : reads_(std::move(options.reads)), log_(std::move(options.log)), feed_(std::move(options.state_mark), options.times) {}

server::StatePort StateHttp::port() {
    return {.wait = [this](std::string_view query) { return wait(query); }, .list = [this](std::string_view query) { return list(query); }};
}

server::JsonAnswer StateHttp::answer(const std::function<Json()>& read) {
    try {
        return {200, lapilli::json::stringify(from_wire(read()))};
    } catch (const Refused& refused) {
        if (refused.code == ErrorCode::Busy) return failed(503, refused.what(), "REVISOR_BUSY");
        return failed(400, refused.what(), failure_code::invalid_argument);
    } catch (const std::exception& error) {
        log_(std::string("Revisor state read failed: ") + error.what());
        return failed(500, "the state cannot be read", nullptr);
    }
}

server::JsonAnswer StateHttp::wait(std::string_view query) {
    return answer([&] {
        const Json params = params_of(query, {"position"});
        {
            const std::lock_guard lock(mutex_);
            if (waiting_ == kStateWaits) throw Refused(ErrorCode::Busy, true, "too many wait already");
            ++waiting_;
        }
        const auto leave = [this](const void*) {
            const std::lock_guard lock(mutex_);
            --waiting_;
        };
        const std::unique_ptr<const void, decltype(leave)> place(this, leave);
        return wait_for_change(feed_, params);
    });
}

server::JsonAnswer StateHttp::list(std::string_view query) {
    return answer([&] { return list_pull_requests(reads_, params_of(query, {"limit"})); });
}

} // namespace revisor::wire
