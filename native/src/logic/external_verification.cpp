// Domain: local-pr-lifecycle
#include "logic/external_verification.hpp"

#include "common/js_ops.hpp"

namespace revisor::logic {

using lapilli::Json;

bool external_verification_clears(const Json* pull_request) {
    const Json* verification = js::get(pull_request, "externalVerification");
    const Json* head = js::get(verification, "headSha");
    return js::equals(js::get(verification, "decision"), "accept") && js::is_string(head)
           && js::strict_equals(head, js::get(pull_request, "headSha"));
}

Json external_verification_decision(const Json* pull_request) {
    const Json* verification = js::get(pull_request, "externalVerification");
    if (!js::truthy(verification)) return nullptr;
    Json out = Json::object();
    // An undefined field drops out of the JSON, as JSON.stringify leaves it.
    for (const char* key : {"source", "by", "at", "runId"})
        if (const Json* value = js::get(verification, key)) out[key] = *value;
    out["current"] = external_verification_clears(pull_request);
    return out;
}

} // namespace revisor::logic
