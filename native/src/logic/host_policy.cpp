// Domain: ui-http-boundary
#include "logic/host_policy.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"

#include "lapilli/text.hpp"
#include "lapilli/url.hpp"

#include <algorithm>
#include <set>

namespace revisor::logic {
namespace {

constexpr std::size_t kMaxAllowedHosts = 64;
constexpr std::size_t kMaxHostLength = 253;

bool is_loopback_name(const std::string& host) { return host == "127.0.0.1" || host == "localhost" || host == "[::1]"; }

} // namespace

std::string host_name(std::string_view value) {
    const std::string candidate = lapilli::text::js_trim(value);
    static const js::JsRegex forbidden(R"([/\\?#@\s])");
    if (candidate.empty() || lapilli::text::js_length(candidate) > kMaxHostLength + 8 || candidate.find("://") != std::string::npos ||
        forbidden.test(candidate))
        return "";
    const auto parsed = lapilli::url::parse("http://" + candidate);
    if (!parsed) return "";
    std::string host = lapilli::text::ascii_lower(parsed->hostname);
    if (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty() || host == "*" || lapilli::text::js_length(host) > kMaxHostLength) return "";
    return host;
}

bool is_loopback_host(std::string_view value) { return is_loopback_name(host_name(value)); }

bool is_loopback_address(std::string_view address) {
    return address.empty() || address == "::1" || address == "127.0.0.1" || lapilli::text::starts_with(address, "::ffff:127.");
}

bool is_cross_site_request(const std::optional<std::string>& fetch_site, const std::optional<std::string>& origin, std::string_view host) {
    if (fetch_site && *fetch_site != "same-origin" && *fetch_site != "none") return true;
    if (!origin) return false;
    const auto parsed = lapilli::url::parse(*origin);
    if (!parsed) return true;
    const std::string from = parsed->hostname + (parsed->port.empty() ? std::string() : ":" + parsed->port);
    return js::to_lower_case(from) != js::to_lower_case(std::string(host));
}

std::vector<std::string> normalize_allowed_hosts(const std::vector<std::string>& values) {
    if (values.size() > kMaxAllowedHosts)
        js::throw_type_error("Allowed hosts must contain at most " + std::to_string(kMaxAllowedHosts) + " entries.");
    std::vector<std::string> hosts;
    std::set<std::string> seen;
    for (const std::string& value : values) {
        const std::string host = host_name(value);
        if (host.empty()) js::throw_type_error("Allowed host is invalid: " + value);
        if (seen.insert(host).second) hosts.push_back(host);
    }
    return hosts;
}

bool is_allowed_host(std::string_view value, const std::vector<std::string>& allowed_hosts) {
    const std::string host = host_name(value);
    return is_loopback_name(host) || std::find(allowed_hosts.begin(), allowed_hosts.end(), host) != allowed_hosts.end();
}

} // namespace revisor::logic
