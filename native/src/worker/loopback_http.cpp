// Domain: review-plan
#include "worker/loopback_http.hpp"

#include "cli/catalog.hpp"
#include "lapilli/http/client.hpp"

namespace revisor::worker {
std::string resolve_service_loopback_url(const std::string& cwd, const std::string& service_code) {
    return "http://127.0.0.1:" + std::to_string(cli::catalog::resolve_service_port(cwd, service_code));
}

HttpTransport default_http_transport() {
    return [](const std::string& method, const std::string& url, const std::string& body,
              std::chrono::milliseconds timeout, HttpFailure* failure) -> std::optional<HttpAnswer> {
        lapilli::http::ClientRequest request;
        request.method = method;
        request.url = url;
        if (method != "GET") {
            request.headers.emplace_back("content-type", "application/json");
            request.body = body;
        } else {
            request.headers.emplace_back("accept", "application/json");
        }
        request.redirect = lapilli::http::RedirectMode::manual;
        request.timeout = timeout;
        request.connect_timeout = timeout;
        request.max_body = 64u * 1024u * 1024u;
        lapilli::http::FetchFailure fetch_failure;
        const auto response = lapilli::http::try_fetch(request, &fetch_failure);
        if (!response) {
            if (failure != nullptr) {
                failure->timed_out = fetch_failure.kind == lapilli::http::FetchErrorKind::timeout;
                failure->message = fetch_failure.message;
            }
            return std::nullopt;
        }
        return HttpAnswer{response->status, response->body};
    };
}

} // namespace revisor::worker
