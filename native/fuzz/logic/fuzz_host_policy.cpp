// Domain: ui-http-boundary
// @spec SPEC-NATIVE-FUZZ
// The Host header, which decides whether a request is answered at all.
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "logic/host_policy.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string value = fuzz::text_of(data, size);
    static_cast<void>(logic::is_loopback_address(value));
    fuzz::require(!logic::is_allowed_host(value, {}) || logic::is_loopback_host(value), "an empty list allows loopback only");
    const std::string host = logic::host_name(value);
    if (!host.empty()) fuzz::require(logic::is_allowed_host(value, {host}), "a host on the list is allowed");
    fuzz::refuses<js::ThrownError>([&] { static_cast<void>(logic::normalize_allowed_hosts({value})); });
    return 0;
}
