// Domain: review-queue-scheduling
#pragma once

#include "lapilli/json.hpp"

#include <cstdint>

namespace revisor::worker {

// One trusted controller transaction. Discard the working copy on any exception.
// No command, transport, approval or review verdict. Clock supplied by the controller.
lapilli::Json review_queue_event(lapilli::Json& pool, const lapilli::Json& event, std::int64_t now);

} // namespace revisor::worker
