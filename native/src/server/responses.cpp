// Domain: ui-http-boundary
// @spec SPEC-NATIVE-NODE-HTTP-ANSWERS
#include "server/responses.hpp"

#include "common/js_json.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"
#include "server/json_values.hpp"

#include <utility>

namespace revisor::server::detail {

Failure failure_of(std::exception_ptr error) {
    Failure out;
    try {
        std::rethrow_exception(error);
    } catch (const ServiceError& e) {
        out.name = e.name();
        out.message = e.what();
        out.is_error = e.is_error();
        out.status = e.status;
        out.code = e.code;
        out.body = e.body;
    } catch (const js::ThrownError& e) {
        out.name = e.name();
        out.message = e.what();
        out.code = e.code();
    } catch (const cli::CliError& e) {
        out.name = "RevisorError";
        out.message = e.what();
    } catch (const std::exception& e) {
        out.message = e.what();
    } catch (...) {
        out.is_error = false;
    }
    return out;
}

std::string message_or(const Failure& failure, const char* fallback) {
    return failure.is_error ? failure.message : std::string(fallback);
}

HttpResponse send(int status, std::string content_type, std::string body, HeaderList extra) {
    HttpResponse response;
    response.status = status;
    response.headers = {
        {"Cache-Control", "no-store"},
        {"Content-Type", std::move(content_type)},
        {"X-Content-Type-Options", "nosniff"},
        {"X-Frame-Options", "DENY"},
    };
    for (auto& header : extra) response.headers.push_back(std::move(header));
    response.body = std::move(body);
    return response;
}

HttpResponse send_json(int status, Json body) {
    prune(body);
    return send(status, "application/json; charset=utf-8", lapilli::json::stringify(body));
}

HttpResponse send_serialized_json(int status, std::string body) {
    return send(status, "application/json; charset=utf-8", std::move(body));
}

HttpResponse error_json(int status, const std::string& message) {
    Json body = Json::object();
    body["error"] = message;
    return send_json(status, std::move(body));
}

HttpResponse request_failed(const Failure& failure) {
    Json body = Json::object();
    body["error"] = message_or(failure, "Request failed.");
    if (!failure.code.empty()) body["code"] = failure.code;
    return send_json(400, std::move(body));
}

HttpResponse answer_failure(const Failure& failure) {
    if (failure.status && (*failure.status == 404 || *failure.status == 409) && truthy_value(failure.body)) {
        return send_json(static_cast<int>(*failure.status), failure.body);
    }
    return request_failed(failure);
}

Json read_json_body(const HttpRequest& request, bool optional, std::size_t max_bytes) {
    if (request.body.size() > max_bytes) throw js::ThrownError("Error", "Request body is too large.");
    const std::string text = js::decode_utf8_lossy(request.body);
    if (optional && text.empty()) return nullptr;
    try {
        return js::parse_json(text);
    } catch (const js::ThrownError&) {
        throw js::ThrownError("Error", "Request body must be valid JSON.");
    }
}

std::string decode_component(std::string_view text) {
    auto decoded = lapilli::url::decode_uri_component(text);
    if (!decoded) throw js::ThrownError("URIError", "URI malformed");
    return *decoded;
}

} // namespace revisor::server::detail
