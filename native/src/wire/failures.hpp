// Domain: service-link
// The failures of the services behind the link that have a number of the contract.
#pragma once

#include "wire/contract.hpp"

#include <string>
#include <string_view>

namespace revisor::wire {

struct KnownFailure {
    /** One of common/failure_code.hpp. */
    std::string_view code;
    ErrorCode number;
    /** `error.kind` of a unit that fails with it. */
    const char* kind;
};

/** Null when `code` has no number. */
const KnownFailure* known_failure(const std::string& code);

} // namespace revisor::wire
