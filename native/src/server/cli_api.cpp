// Domain: ui-http-boundary
#include "server/request_handler.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"
#include "server/contracts.hpp"
#include "server/json_values.hpp"
#include "server/request_routes.hpp"
#include "server/responses.hpp"

#include <algorithm>
#include <cmath>

namespace revisor::server {

using namespace detail;

namespace {

constexpr std::size_t kPushGuardBodyBytes = 1024 * 1024;
constexpr std::size_t kHandoffBodyBytes = 256 * 1024;

} // namespace

std::optional<HttpResponse> RequestRouter::handle_cli_api(HttpRequest& request, const std::string& pathname) {
    for (const auto& route : cli_routes()) {
        if (request.method != route.method) continue;
        const auto match = route_match(route, pathname);
        if (!match) continue;
        const std::string name = route.name;
        const std::string& value = *match;
        if (name == "pullRequestByNumber") {
            const double number = [&] { const Json text(decode_component(value)); return js::to_number(&text); }();
            if (!std::isfinite(number) || std::floor(number) != number || number < 1) {
                return error_json(400, "'" + value + "' is not a local PR number.");
            }
            Json list = call("localPrService.listPullRequests");
            if (!list.is_array()) js::throw_type_error("(intermediate value).find is not a function");
            const Json* listed = nullptr;
            for (const Json& candidate : list) {
                const Json* candidate_number = js::get_strict(&candidate, "number", "candidate.number");
                if (candidate_number != nullptr && candidate_number->is_number()
                    && candidate_number->get<double>() == number) {
                    listed = &candidate;
                    break;
                }
            }
            Json pull_request = listed != nullptr
                ? call("localPrService.getPullRequest", args_of({value_or_undefined(*listed, "id")}))
                : Json(nullptr);
            if (!truthy_value(pull_request)) {
                return error_json(404, "Local PR #" + js::number_to_string(number) + " was not found.");
            }
            return send_json(200, object_of({{"pullRequest", pull_request}}));
        }
        if (name == "bypassMerge") {
            const Json body = read_json_body(request);
            const Json input = validate_bypass_merge(&body);
            Json options = Json::object();
            options["bypass"] = object_of({{"reason", input["reason"]}, {"actor", "cli"}});
            if (input["deferPush"].get<bool>()) options["deferPush"] = true;
            Json pull_request = call("localPrService.mergePullRequest", args_of({decode_component(value), options}));
            return send_json(200, object_of({{"pullRequest", pull_request}}));
        }
        if (name == "forceRetry") {
            const Json body = read_json_body(request, true);
            const Json input = validate_force_retry(&body);
            Json options = object_of({{"fastLane", input["fastLane"]}, {"force", true}});
            Json pull_request = call("localPrService.retryPullRequest", args_of({decode_component(value), options}));
            return send_json(202, object_of({{"pullRequest", pull_request}}));
        }
        if (name == "bypassReviewed") {
            const Json body = read_json_body(request, true);
            const Json input = validate_bypass_reviewed(&body);
            const Json current = call("localPrService.store.getPullRequest", args_of({decode_component(value)}));
            if (!truthy_value(current)) return error_json(404, "Local PR not found.");
            const Json* bypass = js::get(&current, "bypassMerge");
            if (!js::truthy(bypass)) {
                return error_json(409, "Local PR #" + template_text(value_or_undefined(current, "number"))
                                           + " was not bypass-merged.");
            }
            Json merged = bypass->is_object() ? *bypass : Json::object();
            merged["reviewedAfterRecovery"] = true;
            merged["reviewedAt"] = js::iso_now();
            merged["reviewNote"] = input["note"];
            Json pull_request = call("localPrService.store.updatePullRequest",
                                     args_of({value_or_undefined(current, "id"), object_of({{"bypassMerge", merged}})}));
            return send_json(200, object_of({{"pullRequest", pull_request}}));
        }
        if (name == "repositoryWorkflow") {
            const Json body = read_json_body(request);
            const Json input = validate_workflow_change(&body);
            const std::string decoded = decode_component(value);
            Json repository = call("localPrService.store.updateRepositoryWorkflow", args_of({decoded, input["workflow"]}));
            if (!truthy_value(repository)) return error_json(404, "Repository '" + decoded + "' was not found.");
            return send_json(200, object_of({{"repository", repository}}));
        }
        if (name == "pushGuard") {
            const Json body = read_json_body(request, false, kPushGuardBodyBytes);
            const Json push_guard = validate_push_guard_record(&body);
            const Json registered = registered_repository_ignoring_case(decode_component(value));
            if (!truthy_value(registered)) return error_json(404, "Repository not found.");
            Json repository = call("localPrService.store.updatePushGuard",
                                   args_of({value_or_undefined(registered, "repository"), push_guard}));
            return send_json(200, object_of({{"repository", repository}}));
        }
        if (name == "publishPending") {
            const Json body = read_json_body(request, true);
            const Json input = validate_publish_pending(&body);
            Json summary = call("publishPending", args_of({object_of({{"repository", input["repository"]}})}));
            return send_json(200, object_of({{"summary", summary}}));
        }
        if (name == "sweep") {
            return send_json(200, object_of({{"summary", call("localPrService.sweepAutoMerge")}}));
        }
        if (name == "createHandoff") {
            const Json body = read_json_body(request, false, kHandoffBodyBytes);
            const Json input = validate_handoff_creation(&body);
            open_handoff_ledger();
            Json created = call("pushHandoffLedger.create",
                                args_of({input["handoff"], input["sessionId"], input["digest"], input["now"]}));
            return send_json(200, object_of({{"created", created}}));
        }
        if (name == "findHandoff") {
            open_handoff_ledger();
            Json handoff = call("pushHandoffLedger.find", args_of({decode_component(value)}));
            if (!truthy_value(handoff)) return error_json(404, "Push handoff not found.");
            return send_json(200, object_of({{"handoff", handoff}}));
        }
        // transitionHandoff
        const Json body = read_json_body(request, false, kHandoffBodyBytes);
        const Json input = validate_handoff_transition(&body);
        try {
            open_handoff_ledger();
            call("pushHandoffLedger.transition",
                 args_of({decode_component(value), input["from"], input["to"], input["detail"], input["now"]}));
        } catch (const ServiceError& error) {
            if (error.name() == "HandoffTransitionConflictError") return error_json(409, error.what());
            throw;
        }
        return send_json(200, object_of({{"transitioned", true}}));
    }
    return std::nullopt;
}

std::optional<HttpResponse> RequestRouter::handle_quiz(HttpRequest& request, const std::string& pathname,
                                                       const std::string& search, std::string_view prefix) {
    if (!is_quiz_path(pathname, prefix)) return std::nullopt;
    if (!services_.has("quizService")) return error_json(503, "Quiz service is not available.");
    const std::string path = pathname.substr(prefix.size());
    const std::string& method = request.method;
    try {
        if (method == "GET" && path.empty()) {
            const auto query = query_of(search);
            const auto kind = lapilli::url::query_get(query, "kind");
            const auto limit_text = lapilli::url::query_get(query, "limit");
            Json input = Json::object();
            input["kind"] = kind && !kind->empty() ? Json(*kind) : Json(nullptr);
            if (limit_text) {
                const bool digits = !limit_text->empty()
                    && std::all_of(limit_text->begin(), limit_text->end(), [](char c) { return c >= '0' && c <= '9'; });
                if (!digits) {
                    ServiceError error("QuizRequestError", "limit must be a positive integer");
                    error.status = 400;
                    throw error;
                }
                input["limit"] = [&] { const Json text(*limit_text); return js::to_number(&text); }();
            }
            return send_json(200, object_of({{"quizzes", call("quizService.list", args_of({input}))}}));
        }
        if (method == "POST" && path == "/daily") {
            Json body = read_json_body(request, true);
            if (body.is_null()) body = Json::object();
            const Json* date = js::get(&body, "date");
            const Json* repository = js::get(&body, "repository");
            Json input = Json::object();
            input["date"] = js::is_string(date) ? *date : Json(nullptr);
            input["repository"] = js::is_string(repository) ? *repository : Json(nullptr);
            Json result = call("quizService.requestDaily", args_of({input}));
            const bool created = result.is_object() && js::truthy(js::get(&result, "created"));
            return send_json(created ? 202 : 200, result);
        }
        if (method == "POST" && path == "/sweep") return send_json(202, call("quizService.sweepMerged"));
        if (auto id = quiz_segment(path, "/retry"); method == "POST" && id) {
            return send_json(202, object_of({{"quiz", call("quizService.retry", args_of({*id}))}}));
        }
        if (auto id = quiz_segment(path, "/attempts"); method == "POST" && id) {
            const Json body = read_json_body(request);
            return send_json(201, object_of({{"result", call("quizService.submitAttempt", args_of({*id, body}))}}));
        }
        if (auto id = quiz_segment(path, ""); method == "GET" && id) {
            return send_json(200, object_of({{"quiz", call("quizService.get", args_of({*id}))}}));
        }
        return error_json(404, "Not found.");
    } catch (...) {
        const Failure failure = failure_of(std::current_exception());
        if (failure.name == "QuizRequestError" && failure.is_error) {
            return error_json(failure.status ? static_cast<int>(*failure.status) : 500, failure.message);
        }
        if (failure.is_error && starts_with(failure.message, "Request body ")) return error_json(400, failure.message);
        return error_json(500, "Quiz request failed.");
    }
}

} // namespace revisor::server
