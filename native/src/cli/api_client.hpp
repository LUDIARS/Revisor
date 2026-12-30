// Domain: ui-http-boundary
// The CLI's client for the Revisor server's loopback API (src/revisor-api-client.mjs). The CLI and
// the hooks never open the state DB; they read and write through this client.
//   - plain HTTP to 127.0.0.1 only, at the port Excubitor gives the service;
//   - mutating requests (and authenticated reads) carry the workflow token from the encrypted
//     local config as `authorization: Bearer ...`;
//   - 2 minutes per call by default, 60 minutes for merge / publish / sweep; at most 64 MiB back.
#pragma once

#include "cli/context.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace revisor::cli {

inline constexpr std::chrono::milliseconds kDefaultApiTimeout{2 * 60 * 1000};
inline constexpr std::chrono::milliseconds kLongApiTimeout{60 * 60 * 1000};

/** RevisorApiError: a non-2xx answer. */
class ApiError : public CliError {
public:
    ApiError(const std::string& message, int status, Json body)
        : CliError(message), status_(status), body_(std::move(body)) {}
    [[nodiscard]] int status() const noexcept { return status_; }
    [[nodiscard]] const Json& body() const noexcept { return body_; }

private:
    int status_;
    Json body_;
};

/** RevisorServerUnavailableError: the server could not be reached at all. */
class ServerUnavailableError : public CliError {
public:
    using CliError::CliError;
};

struct ApiCallOptions {
    std::chrono::milliseconds timeout = kDefaultApiTimeout;
    std::vector<std::pair<std::string, std::string>> query;
    bool authenticated = false;
};

class ApiClient {
public:
    explicit ApiClient(Env env, std::optional<std::string> base_url = std::nullopt);

    /** The parsed JSON answer (null for an empty body). Throws ApiError / CliError. */
    Json get(const std::string& path, const ApiCallOptions& options = {});
    Json post(const std::string& path, const Json& body, const ApiCallOptions& options = {});
    Json patch(const std::string& path, const Json& body, const ApiCallOptions& options = {});

private:
    Json call(const std::string& method, const std::string& path, const Json* body, const ApiCallOptions& options);
    const std::string& base();

    Env env_;
    std::optional<std::string> base_;
};

/** workflowAuthorizationHeaders(env): the bearer header, or the Japanese guidance when the token is unreadable. */
std::string workflow_authorization(const Env& env);

} // namespace revisor::cli
