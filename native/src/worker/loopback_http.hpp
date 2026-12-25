// Domain: review-plan
// HTTP calls to the services of this machine, found by their catalog port.
#pragma once


#include <chrono>
#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

/** resolveServiceLoopbackUrl(cwd, code): http://127.0.0.1:<catalog port>. Throws RevisorError (CliError). */
std::string resolve_service_loopback_url(const std::string& cwd, const std::string& service_code);

/** A loopback HTTP call (fetch). nullopt with `error` filled when no response came. */
struct HttpAnswer {
    int status = 0;
    std::string body;
};
struct HttpFailure {
    bool timed_out = false;
    std::string message;
};
using HttpTransport = std::function<std::optional<HttpAnswer>(const std::string& method, const std::string& url,
                                                              const std::string& body, std::chrono::milliseconds timeout,
                                                              HttpFailure* failure)>;
/** The default transport (Lapilli's HTTP client, no redirects). */
HttpTransport default_http_transport();

} // namespace revisor::worker
