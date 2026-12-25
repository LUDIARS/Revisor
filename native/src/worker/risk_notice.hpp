// Domain: pr-notification
// The risk notice's text and its post to the system channel of Concordia: src/risk-notice.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/loopback_http.hpp"

#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

std::string risk_notice_text(const Json* event, const Json* pull_request);

/** POST url with a JSON body; nullopt when the request failed (time-out, refused). */
using RiskTransport = std::function<std::optional<HttpAnswer>(const std::string& url, const std::string& body)>;
/** notifyRiskSystem({ baseUrl, event, pullRequest, transport }). */
std::string notify_risk_system(const Json* base_url, const Json* event, const Json* pull_request,
                               const RiskTransport& transport);

} // namespace revisor::worker
