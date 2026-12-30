// Domain: pr-notification
// The store as LocalPrReporter and the risk cycle reach it: the C++ state store in the worker, a scripted
// one in the parity harness. A missing record is a null Json.
#pragma once

#include "lapilli/json.hpp"

#include <functional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

struct ReporterStore {
    std::function<Json(const Json& id)> get_pull_request;
    std::function<void(const Json& id, const Json& patch)> update_pull_request;
    /** create_patch gets the current record and returns the patch; the answer is the updated record. */
    std::function<Json(const Json& id, const std::function<Json(const Json& current)>& create_patch)>
        update_pull_request_with;
    /** Empty when the store has no event log. */
    std::function<void(const Json& id, const Json& event)> append_pull_request_event;
    /** The store's file path, empty for an in-memory store (the risk cycle locks on it). */
    std::string path;
};

using Clock = std::function<std::string()>;

} // namespace revisor::worker
