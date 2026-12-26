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
    Seat(std::atomic<std::size_t>& taken, std::size_t limit) : taken_(taken) {
        if (taken_.fetch_add(1) < limit) return;
        --taken_;
        throw Refused(ErrorCode::Busy, true, "too many requests of this kind; try again shortly");
    }
    ~Seat() { --taken_; }
    Seat(const Seat&) = delete;
    Seat& operator=(const Seat&) = delete;

private:
    std::atomic<std::size_t>& taken_;
};

std::string answer_of(const SingleCall& call, std::atomic<std::size_t>& taken, const celeritas::Request& request) {
    if (std::ranges::find(call.callers, request.caller.service) == call.callers.end()) {
        throw Refused(ErrorCode::Forbidden, false, "the service is not a caller of this operation");
    }
    const Seat seat(taken, call.at_once);
    portus::CborEncoded body = portus::cbor_encode(call.answer(request.params));
    if (!body.bytes) throw std::runtime_error(std::string("cannot encode the answer: ") + portus::to_string(body.failure));
    return *std::move(body.bytes);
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

celeritas::Operation single_call(SingleCall call, Log log) {
    celeritas::Operation out;
    out.number = static_cast<std::uint16_t>(call.number);
    out.contract_versions = {kContractVersion};
    out.errors = contract_errors();
    out.handle = [call = std::move(call), log = std::move(log), taken = std::make_shared<std::atomic<std::size_t>>(0)](
                     celeritas::Request&& request, const celeritas::Reply& reply) {
        try {
            reply.finish(answer_of(call, *taken, request));
        } catch (const Refused& refused) {
            reply.refuse(to_refusal(refused));
        } catch (const std::exception& error) {
            log("Revisor service link: operation " + std::to_string(request.operation) + " failed: " + error.what());
            reply.refuse({.code = number(ErrorCode::Internal), .retryable = true, .message = "internal error"});
        }
    };
    return out;
}

} // namespace revisor::wire
