// Domain: ui-http-boundary
// The answers of the HTTP handlers (ui-server.mjs send / sendJson / sendSerializedJson) and what a thrown
// value looks like to their catch blocks. Internal to server/.
#pragma once

#include "lapilli/json.hpp"
#include "server/http_server.hpp"
#include "server/request_handler.hpp"

#include <cstddef>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

namespace revisor::server::detail {

using lapilli::Json;

inline constexpr std::size_t kMaxBodyBytes = 64 * 1024;

/** What a thrown value looks like to the routes' catch blocks. */
struct Failure {
    std::string name = "Error";
    std::string message;
    bool is_error = true;
    std::optional<double> status;
    std::string code;
    Json body = undefined_value();
};

Failure failure_of(std::exception_ptr error);
/** `error instanceof Error ? error.message : fallback` */
std::string message_or(const Failure& failure, const char* fallback);

HttpResponse send(int status, std::string content_type, std::string body, HeaderList extra = {});
HttpResponse send_json(int status, Json body);
HttpResponse send_serialized_json(int status, std::string body);
HttpResponse error_json(int status, const std::string& message);
/** 400 { error, code? }: `code` only when the error was thrown with one. */
HttpResponse request_failed(const Failure& failure);
/** A failure that brings its own 404 or 409 answer keeps it; any other is a 400. */
HttpResponse answer_failure(const Failure& failure);

/** readJsonBody(request, { optional, maxBytes }). */
Json read_json_body(const HttpRequest& request, bool optional = false, std::size_t max_bytes = kMaxBodyBytes);
/** decodeURIComponent: URIError "URI malformed". */
std::string decode_component(std::string_view text);

} // namespace revisor::server::detail
