// Domain: ui-http-boundary
// Port of src/host-policy.mjs: which Host headers the server answers (loopback plus a configured list).
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::logic {

/** hostName(value): the lower-case host without a trailing dot, or "" when the value is not a bare host. */
std::string host_name(std::string_view value);
bool is_loopback_host(std::string_view value);
/** isLoopbackAddress(address); an empty address counts as loopback, as in Node. */
bool is_loopback_address(std::string_view address);
/**
 * isCrossSiteRequest({ "sec-fetch-site", origin, host }): a page of another site made the browser send it. An image has no
 * Origin, hence Sec-Fetch-Site; what other services and the CLI send has neither.
 */
bool is_cross_site_request(const std::optional<std::string>& fetch_site, const std::optional<std::string>& origin, std::string_view host);
/** normalizeAllowedHosts(values); throws js::ThrownError("TypeError") on a bad list. */
std::vector<std::string> normalize_allowed_hosts(const std::vector<std::string>& values);
bool is_allowed_host(std::string_view value, const std::vector<std::string>& allowed_hosts);

} // namespace revisor::logic
