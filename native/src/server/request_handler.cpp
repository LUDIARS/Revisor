// Domain: ui-http-boundary
#include "server/request_handler.hpp"

#include "cli/config_store.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"
#include "logic/host_policy.hpp"
#include "logic/local_contracts.hpp"
#include "server/contracts.hpp"
#include "server/json_values.hpp"
#include "server/request_routes.hpp"
#include "server/responses.hpp"

#include <utility>

namespace revisor::server {

namespace config = cli::config;

using namespace detail;

namespace {

std::string reject_upgrade(int status, const char* reason) {
    return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
}

bool origin_matches_host(const std::optional<std::string>& origin, const std::string& host) {
    const auto parsed = lapilli::url::parse(origin.value_or("undefined"));
    if (!parsed) return false;
    const std::string url_host = parsed->hostname + (parsed->port.empty() ? std::string() : ":" + parsed->port);
    return js::to_lower_case(url_host) == js::to_lower_case(host);
}

std::optional<std::string> selected_protocol(const std::optional<std::string>& header, const std::string& token) {
    const std::string text = header.value_or("");
    std::size_t start = 0;
    while (true) {
        const std::size_t comma = text.find(',', start);
        const std::string value = js::trim(text.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (starts_with(value, "revisor-session.")) {
            const std::string supplied = value.substr(std::string_view("revisor-session.").size());
            if (token_matches(token, supplied)) return value;
            return std::nullopt;
        }
        if (comma == std::string::npos) return std::nullopt;
        start = comma + 1;
    }
}

} // namespace

Json undefined_value() { return Json(Json::value_t::discarded); }
bool is_undefined(const Json& value) { return value.is_discarded(); }

void strip_undefined(Json& value) { prune(value); }

std::optional<std::string> bearer_token(const std::optional<std::string>& value) {
    if (!value) return std::nullopt;
    static const js::JsRegex pattern(R"(^Bearer\s+(.+)$)", "i");
    const auto match = pattern.exec(js::trim(*value));
    if (!match || !match->groups[1]) return std::nullopt;
    return *match->groups[1];
}

bool token_matches(std::string_view expected, const std::optional<std::string>& supplied) {
    if (!supplied || expected.size() != supplied->size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        diff |= static_cast<unsigned char>(expected[i] ^ (*supplied)[i]);
    return diff == 0;
}

// -------------------------------------------------------------------------------------------------
// RequestRouter

RequestRouter::RequestRouter(Services& services, RequestHandlerOptions options)
    : services_(services), options_(std::move(options)), allowed_hosts_(config::read_allowed_hosts(options_.env)) {}

Json RequestRouter::call(std::string_view name, Json args, std::string* identity) {
    return services_.call(name, args, identity);
}

Json RequestRouter::review_work() {
    Json review_queue = call("queue.state");
    const bool workers = services_.has("reviewWorkers");
    Json state = workers ? call("reviewWorkers.state") : undefined_value();
    Json progress = workers && services_.has("reviewWorkers.progress")
        ? call("reviewWorkers.progress", args_of({review_queue}))
        : undefined_value();
    Json out = Json::object();
    out["reviewQueue"] = review_queue;
    out["workers"] = or_default(std::move(state), object_of({{"queues", Json::array()}}));
    out["progress"] = or_default(std::move(progress), Json::object());
    return out;
}

/** server.mjs registeredRepository: by id or full name, then localPrService.getRepository. */
Json RequestRouter::registered_repository(const std::string& identifier) {
    Json repositories = services_.has("localPrService.store") && services_.has("localPrService.store.listRepositories")
        ? call("localPrService.store.listRepositories")
        : undefined_value();
    repositories = or_default(std::move(repositories), Json::array());
    if (!repositories.is_array()) js::throw_type_error("repositories.find is not a function");
    for (const Json& entry : repositories) {
        if (js::equals(js::get_strict(&entry, "id", "entry.id"), identifier)
            || js::equals(js::get(&entry, "repository"), identifier)) {
            return entry;
        }
    }
    Json found = services_.has("localPrService.getRepository")
        ? call("localPrService.getRepository", args_of({identifier}))
        : undefined_value();
    return or_default(std::move(found), nullptr);
}

/** server-cli-api.mjs registeredRepository: by id, or the full name ignoring case. */
Json RequestRouter::registered_repository_ignoring_case(const std::string& identifier) {
    Json repositories = services_.has("localPrService.store") && services_.has("localPrService.store.listRepositories")
        ? call("localPrService.store.listRepositories")
        : undefined_value();
    repositories = or_default(std::move(repositories), Json::array());
    if (!repositories.is_array()) js::throw_type_error("repositories.find is not a function");
    const std::string wanted = js::to_lower_case(identifier);
    for (const Json& entry : repositories) {
        const Json* repository = js::get(&entry, "repository");
        const std::string name = repository == nullptr ? std::string("undefined") : js::to_string(repository);
        if (js::equals(js::get_strict(&entry, "id", "entry.id"), identifier) || js::to_lower_case(name) == wanted) {
            return entry;
        }
    }
    return nullptr;
}

void RequestRouter::open_handoff_ledger() { call("pushHandoffLedger"); }

// -------------------------------------------------------------------------------------------------

HttpResponse RequestRouter::handle(HttpRequest& request) {
    const auto host_header = request.header("host");
    const std::string host = host_header.value_or("127.0.0.1");
    const auto url = request_url(request.url.empty() ? std::string("/") : request.url, "http://" + host);
    if (!url) {
        // node:http rejects the handler's promise here and never answers (an unhandled
        // rejection); the native server answers instead.
        return error_json(400, "Invalid URL");
    }
    if (!is_local_api(url->pathname)) return handle_ui(request);
    if (!logic::is_loopback_address(request.remote_address)) return error_json(403, "Loopback client required.");
    const bool token_free_read = request.method == "GET" && logic::is_loopback_host(host)
        && !logic::is_cross_site_request(request.header("sec-fetch-site"), request.header("origin"), host_header.value_or(""))
        && !starts_with(url->pathname, "/v1/push-handoffs");
    if (!token_free_read) {
        std::string expected;
        try {
            expected = config::read_workflow_token(options_.env);
        } catch (...) {
            return error_json(503, "Revisor is not configured.");
        }
        auto supplied = bearer_token(request.header("authorization"));
        if (!supplied) supplied = request.header("x-pr-gate-token");
        if (!token_matches(expected, supplied)) return error_json(401, "unauthorized");
    }
    try {
        return handle_api(request, host, url->pathname, url->search);
    } catch (...) {
        const Failure failure = failure_of(std::current_exception());
        return request_failed(failure);
    }
}

HttpResponse RequestRouter::handle_api(HttpRequest& request, const std::string& host, const std::string& pathname,
                                       const std::string& search) {
    (void)host;
    if (auto handled = handle_cli_api(request, pathname)) return std::move(*handled);
    if (auto handled = handle_quiz(request, pathname, search, "/v1/quizzes")) return std::move(*handled);
    if (auto handled = handle_state(request, pathname, search)) return std::move(*handled);
    const std::string& method = request.method;
    const auto query = query_of(search);
    if (method == "POST" && pathname == "/v1/repositories") {
        const Json body = read_json_body(request);
        Json repository = call("localPrService.registerRepository", args_of({logic::validate_repository_registration(&body)}));
        return send_json(201, object_of({{"repository", repository}}));
    }
    if (method == "GET" && pathname == "/v1/repositories") {
        return send_json(200, object_of({{"repositories", call("localPrService.listRepositories")}}));
    }
    const auto not_found_repository = [] { return error_json(404, "Repository not found."); };
    if (auto changes = segment(pathname, "/v1/repositories/", "/changes"); method == "GET" && changes) {
        const std::string id = decode_component(*changes);
        const Json repository = registered_repository(id);
        if (!truthy_value(repository)) return not_found_repository();
        Json input = Json::object();
        input["repository"] = repository;
        input["from"] = nullable(lapilli::url::query_get(query, "from"));
        input["to"] = nullable(lapilli::url::query_get(query, "to"));
        return send_json(200, call("collectRepositoryChanges", args_of({input})));
    }
    if (auto state = segment(pathname, "/v1/repositories/", "/release-state"); method == "GET" && state) {
        const Json repository = registered_repository(decode_component(*state));
        if (!truthy_value(repository)) return not_found_repository();
        return send_json(200, object_of({{"releaseState", call("releaseService.releaseState",
                                                               args_of({value_or_undefined(repository, "repository")}))}}));
    }
    const auto release = segment(pathname, "/v1/repositories/", "/releases");
    const auto notify = segment(pathname, "/v1/repositories/", "/notify");
    if (method == "PATCH" && notify) {
        const Json repository = registered_repository(decode_component(*notify));
        if (!truthy_value(repository)) return not_found_repository();
        const Json body = read_json_body(request);
        const Json notify_value = logic::repository_notify(js::get_strict(&body, "notify", "body.notify"));
        Json updated = call("localPrService.updateRepositoryNotify",
                            args_of({value_or_undefined(repository, "repository"), notify_value}));
        return send_json(200, object_of({{"repository", updated}}));
    }
    if (method == "POST" && release) {
        const Json repository = registered_repository(decode_component(*release));
        if (!truthy_value(repository)) return not_found_repository();
        try {
            const Json body = read_json_body(request);
            const Json input = validate_manual_release(&body);
            Json result = call("releaseService.release", args_of({value_or_undefined(repository, "repository"), input}));
            return send_json(200, object_of({{"release", result}}));
        } catch (...) {
            const Failure failure = failure_of(std::current_exception());
            static const js::JsRegex conflict("Version changed|uninitialized|checked out|must be committed|not managed");
            const bool is_conflict = failure.name == "RevisorError"
                || conflict.test(failure.is_error ? failure.message : std::string());
            return error_json(is_conflict ? 409 : 400, message_or(failure, "Release failed."));
        }
    }
    if (method == "POST" && pathname == "/v1/local-prs") {
        const Json body = read_json_body(request);
        Json pull_request = call("localPrService.submitPullRequest", args_of({logic::validate_pull_request_submission(&body)}));
        return send_json(202, object_of({{"pullRequest", pull_request}}));
    }
    if (method == "GET" && pathname == "/v1/local-prs") return list_response(api_lists_, search);
    if (method == "GET" && pathname == "/v1/test-workflow") {
        return send_json(200, object_of({{"products", call("localPrService.testWorkflowProducts")}}));
    }
    if (method == "GET" && pathname == "/v1/service-versions") {
        Json versions;
        try {
            Json repositories = services_.has("localPrService.store") && services_.has("localPrService.store.listRepositories")
                ? call("localPrService.store.listRepositories")
                : undefined_value();
            Json input = Json::object();
            input["services"] = string_array(lapilli::url::query_get_all(query, "service"));
            input["cwd"] = options_.cwd;
            input["repositories"] = or_default(std::move(repositories), Json::array());
            versions = call("collectServiceVersions", args_of({input}));
        } catch (...) {
            const Failure failure = failure_of(std::current_exception());
            return error_json(400, message_or(failure, "Service versions are unavailable."));
        }
        return send_json(200, object_of({{"versions", versions}}));
    }
    if (method == "GET" && pathname == "/v1/review-work") return send_json(200, review_work());
    if (auto merge = segment(pathname, "/v1/local-prs/", "/merge"); method == "POST" && merge) {
        const Json body = read_json_body(request, true);
        const Json options = validate_merge_options(&body);
        Json args = args_of({decode_component(*merge)});
        if (options["deferPush"].get<bool>()) args.push_back(object_of({{"deferPush", true}}));
        return send_json(200, object_of({{"pullRequest", call("localPrService.mergePullRequest", args)}}));
    }
    if (auto close = segment(pathname, "/v1/local-prs/", "/close"); method == "POST" && close) {
        Json body;
        try {
            body = read_json_body(request);
        } catch (...) {
            body = nullptr;
        }
        const Json* reason = js::get(&body, "reason");
        Json options = object_of({{"reason", js::is_string(reason) ? *reason : Json(nullptr)}});
        Json pull_request = call("localPrService.closePullRequest", args_of({decode_component(*close), options}));
        return send_json(200, object_of({{"pullRequest", pull_request}}));
    }
    if (auto retry = segment(pathname, "/v1/local-prs/", "/retry"); method == "POST" && retry) {
        const Json body = read_json_body(request, true);
        Json retry_options = logic::validate_review_retry(&body);
        if (!js::nullish(js::get(&body, "session_id"))) {
            const Json promotion = logic::validate_fast_lane_promotion(&body);
            retry_options["noticeSessionId"] = value_or_undefined(promotion, "sessionId");
        }
        Json pull_request = call("localPrService.retryPullRequest", args_of({decode_component(*retry), retry_options}));
        return send_json(202, object_of({{"pullRequest", pull_request}}));
    }
    if (auto id = segment(pathname, "/v1/local-prs/", "/verification"); method == "POST" && id) {
        return record_verification(request, *id);
    }
    if (auto fast_lane = segment(pathname, "/v1/local-prs/", "/fast-lane"); method == "POST" && fast_lane) {
        const Json body = read_json_body(request, true);
        const Json promotion = logic::validate_fast_lane_promotion(&body);
        Json pull_request = call("localPrService.promotePullRequest", args_of({decode_component(*fast_lane), promotion}));
        return send_json(200, object_of({{"pullRequest", pull_request}}));
    }
    if (auto detail = segment(pathname, "/v1/local-prs/", ""); method == "GET" && detail) {
        Json pull_request = call("localPrService.getPullRequest", args_of({decode_component(*detail)}));
        if (!truthy_value(pull_request)) return error_json(404, "Local PR not found.");
        return send_json(200, object_of({{"pullRequest", pull_request}}));
    }
    return error_json(404, "Not found.");
}

std::optional<HttpResponse> RequestRouter::handle_state(const HttpRequest& request, const std::string& pathname, const std::string& search) {
    const auto& answer = pathname == kStateWaitPath ? options_.state.wait : options_.state.list;
    if (request.method != "GET" || !is_state_path(pathname) || !answer) return std::nullopt;
    JsonAnswer out = answer(std::string_view(search).substr(search.empty() ? 0 : 1));
    return send_serialized_json(out.status, std::move(out.body));
}

HttpResponse RequestRouter::record_verification(HttpRequest& request, const std::string& encoded_id) {
    try {
        const std::string id = decode_component(encoded_id);
        const Json body = read_json_body(request);
        Json pull_request = call("localPrService.recordExternalVerification",
                                 args_of({id, logic::validate_external_verification(&body)}));
        return send_json(200, object_of({{"pullRequest", pull_request}}));
    } catch (...) {
        return answer_failure(failure_of(std::current_exception()));
    }
}

// -------------------------------------------------------------------------------------------------
// pr-websocket.mjs

UpgradeAnswer RequestRouter::upgrade(const HttpRequest& request) {
    const std::string host = request.header("host").value_or("");
    const auto url = request_url(request.url.empty() ? std::string("/") : request.url,
                                 "http://" + (host.empty() ? std::string("localhost") : host));
    if (!url) return {reject_upgrade(400, "Bad Request"), false};
    if (url->pathname != "/v1/pr-events") return {reject_upgrade(404, "Not Found"), false};
    if (!logic::is_loopback_address(request.remote_address)) return {reject_upgrade(403, "Forbidden"), false};
    std::vector<std::string> configured;
    try {
        configured = config::read_allowed_hosts(options_.env);
    } catch (...) {
        return {reject_upgrade(503, "Service Unavailable"), false};
    }
    if (!logic::is_allowed_host(host, configured) || !origin_matches_host(request.header("origin"), host)) {
        return {reject_upgrade(403, "Forbidden"), false};
    }
    const auto protocol = selected_protocol(request.header("sec-websocket-protocol"), options_.session_token);
    const auto key = request.header("sec-websocket-key");
    const std::string decoded_key = js::node_base64_decode(key.value_or(""));
    const auto upgrade_header = request.header("upgrade");
    if (request.method != "GET" || js::to_lower_case(upgrade_header.value_or("undefined")) != "websocket"
        || !header_equals(request.header("sec-websocket-version"), "13") || decoded_key.size() != 16 || !protocol) {
        return {reject_upgrade(400, "Bad Request"), false};
    }
    return {"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "
                + websocket_accept(*key) + "\r\nSec-WebSocket-Protocol: " + *protocol + "\r\n\r\n",
            true};
}

} // namespace revisor::server
