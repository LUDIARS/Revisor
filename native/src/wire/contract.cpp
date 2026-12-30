// Domain: service-link
#include "wire/contract.hpp"

#include <portus/cbor.hpp>

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <utility>

namespace revisor::wire {
namespace {

constexpr std::uint16_t number(ErrorCode code) { return static_cast<std::uint16_t>(code); }

/** One of the places of an operation, for as long as a request runs. */
class Seat {
public:
    Seat(std::shared_ptr<std::atomic<std::size_t>> taken, std::size_t limit) : taken_(std::move(taken)) {
        if (taken_->fetch_add(1) < limit) return;
        --*taken_;
        throw Refused(ErrorCode::Busy, true, "too many requests of this kind; try again shortly");
    }
    ~Seat() { --*taken_; }
    Seat(const Seat&) = delete;
    Seat& operator=(const Seat&) = delete;

private:
    const std::shared_ptr<std::atomic<std::size_t>> taken_;
};

std::string answer_of(const SingleCall& call, const celeritas::Request& request) {
    portus::CborEncoded body = portus::cbor_encode(call.answer(request.params));
    if (!body.bytes) throw std::runtime_error(std::string("cannot encode the answer: ") + portus::to_string(body.failure));
    return *std::move(body.bytes);
}

/** Runs `act`, and answers what it throws. */
void answering(const celeritas::Reply& reply, std::uint16_t operation, const Log& log, const std::function<void()>& act) {
    try {
        act();
    } catch (const Refused& refused) {
        reply.refuse(to_refusal(refused));
    } catch (const std::exception& error) {
        log("Revisor service link: operation " + std::to_string(operation) + " failed: " + error.what());
        reply.refuse({.code = number(ErrorCode::Internal), .retryable = true, .message = "internal error"});
    }
}

} // namespace

celeritas::ContractErrors contract_errors() {
    return {.version_unsupported = number(ErrorCode::VersionUnsupported),
            .unauthenticated = number(ErrorCode::Unauthenticated),
            .busy = number(ErrorCode::Busy),
            .unavailable = number(ErrorCode::Internal)};
}

celeritas::Refusal to_refusal(const Refused& refused) {
    return {.code = number(refused.code), .retryable = refused.retryable, .message = refused.what()};
}

bool is_known(const celeritas::Request& request, const celeritas::ChainService::Advance& advance) {
    const auto context = portus::parse_chain_context(request.params.at("ctx"));
    return context.value && advance({request.caller.service, context.value->chain, context.value->call}, [](portus::ChainTree&, std::int64_t) {});
}

bool is_worker_name(std::string_view service) {
    constexpr std::string_view kPrefix = "concordia_worker_";
    return service.starts_with(kPrefix) && service.size() > kPrefix.size() && service.size() <= 50
        && service.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string_view::npos;
}

celeritas::Operation single_call(SingleCall call, Log log) {
    celeritas::Operation out;
    out.number = static_cast<std::uint16_t>(call.number);
    out.contract_versions = {kContractVersion};
    out.errors = contract_errors();
    out.handle = [call = std::make_shared<const SingleCall>(std::move(call)), log = std::move(log),
                  taken = std::make_shared<std::atomic<std::size_t>>(0)](celeritas::Request&& request, const celeritas::Reply& reply) {
        answering(reply, request.operation, log, [&] {
            if (std::ranges::find(call->callers, request.caller.service) == call->callers.end()
                && !(call->workers && is_worker_name(request.caller.service))) {
                throw Refused(ErrorCode::Forbidden, false, "the service is not a caller of this operation");
            }
            const auto seat = std::make_shared<const Seat>(taken, call->at_once);
            if (call->crew == nullptr) {
                reply.finish(answer_of(*call, request));
                return;
            }
            call->crew->post([call, log, seat, request = std::move(request), reply] {
                answering(reply, request.operation, log, [&] { reply.finish(answer_of(*call, request)); });
            });
        });
    };
    return out;
}

} // namespace revisor::wire
