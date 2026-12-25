// Domain: ui-http-boundary
#include "server/request_handler.hpp"

#include "cli/config_store.hpp"
#include "cli/push_guard.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/url.hpp"
#include "logic/host_policy.hpp"
#include "logic/local_contracts.hpp"
#include "server/contracts.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <set>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace revisor::server {

namespace config = cli::config;

Json undefined_value() { return Json(Json::value_t::discarded); }
bool is_undefined(const Json& value) { return value.is_discarded(); }

namespace {

constexpr std::size_t kMaxBodyBytes = 64 * 1024;
constexpr std::size_t kPushGuardBodyBytes = 1024 * 1024;
constexpr std::size_t kHandoffBodyBytes = 256 * 1024;

const char* const kListParamsError =
    "view must be full|summary, state must be open|merged|closed|all, and include must be reviewReport.";

// ---------------------------------------------------------------------------------------------
// What a thrown value looks like to the routes' catch blocks.

struct Failure {
    std::string name = "Error";
    std::string message;
    bool is_error = true;
    std::optional<double> status;
    std::string code;
    Json body = undefined_value();
};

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

/** `error instanceof Error ? error.message : fallback` */
std::string message_or(const Failure& failure, const char* fallback) {
    return failure.is_error ? failure.message : std::string(fallback);
}

// ---------------------------------------------------------------------------------------------
// Responses (ui-server.mjs send / sendJson / sendSerializedJson).

void prune(Json& value) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end();) {
            if (it->is_discarded()) {
                it = value.erase(it);
            } else {
                prune(*it);
                ++it;
            }
        }
    } else if (value.is_array()) {
        for (Json& item : value) prune(item);
    }
}

} // namespace

void strip_undefined(Json& value) { prune(value); }

namespace {

HttpResponse send(int status, std::string content_type, std::string body, HeaderList extra = {}) {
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

HttpResponse send_answer(JsonAnswer answer) { return send_serialized_json(answer.status, std::move(answer.body)); }

HttpResponse error_json(int status, const std::string& message) {
    Json body = Json::object();
    body["error"] = message;
    return send_json(status, std::move(body));
}

/** 400 { error, code? }: `code` only when the error was thrown with one. */
HttpResponse request_failed(const Failure& failure) {
    Json body = Json::object();
    body["error"] = message_or(failure, "Request failed.");
    if (!failure.code.empty()) body["code"] = failure.code;
    return send_json(400, std::move(body));
}

Json object_of(std::initializer_list<std::pair<const char*, Json>> members) {
    Json out = Json::object();
    for (const auto& [key, value] : members) out[key] = value;
    return out;
}

/** readJsonBody(request, { optional, maxBytes }). */
Json read_json_body(const HttpRequest& request, bool optional = false, std::size_t max_bytes = kMaxBodyBytes) {
    if (request.body.size() > max_bytes) throw js::ThrownError("Error", "Request body is too large.");
    const std::string text = js::decode_utf8_lossy(request.body);
    if (optional && text.empty()) return nullptr;
    try {
        return js::parse_json(text);
    } catch (const js::ThrownError&) {
        throw js::ThrownError("Error", "Request body must be valid JSON.");
    }
}

/** decodeURIComponent: URIError "URI malformed". */
std::string decode_component(std::string_view text) {
    auto decoded = lapilli::url::decode_uri_component(text);
    if (!decoded) throw js::ThrownError("URIError", "URI malformed");
    return *decoded;
}

// ---------------------------------------------------------------------------------------------
// Path patterns (/^prefix([^/]+)suffix$/).

std::optional<std::string> segment(std::string_view path, std::string_view prefix, std::string_view suffix) {
    if (path.size() <= prefix.size() + suffix.size()) return std::nullopt;
    if (path.substr(0, prefix.size()) != prefix) return std::nullopt;
    if (path.substr(path.size() - suffix.size()) != suffix) return std::nullopt;
    const std::string_view middle = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    if (middle.empty() || middle.find('/') != std::string_view::npos) return std::nullopt;
    return std::string(middle);
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

struct CliRoute {
    const char* method;
    const char* prefix;
    /** nullptr: the whole path is `prefix` (no segment). */
    const char* suffix;
    const char* name;
};

// server-cli-api.mjs ROUTES, in order.
const CliRoute kCliRoutes[] = {
    {"GET", "/v1/local-prs/number/", "", "pullRequestByNumber"},
    {"POST", "/v1/local-prs/", "/bypass-merge", "bypassMerge"},
    {"POST", "/v1/local-prs/", "/force-retry", "forceRetry"},
    {"POST", "/v1/local-prs/", "/bypass-reviewed", "bypassReviewed"},
    {"PATCH", "/v1/repositories/", "/workflow", "repositoryWorkflow"},
    {"POST", "/v1/repositories/", "/push-guard", "pushGuard"},
    {"POST", "/v1/publish-pending", nullptr, "publishPending"},
    {"POST", "/v1/sweep", nullptr, "sweep"},
    {"POST", "/v1/push-handoffs", nullptr, "createHandoff"},
    {"GET", "/v1/push-handoffs/", "", "findHandoff"},
    {"POST", "/v1/push-handoffs/", "/transition", "transitionHandoff"},
};

std::optional<std::string> route_match(const CliRoute& route, std::string_view path) {
    if (route.suffix == nullptr) {
        if (path == route.prefix) return std::string();
        return std::nullopt;
    }
    return segment(path, route.prefix, route.suffix);
}

bool is_cli_api(std::string_view path) {
    for (const auto& route : kCliRoutes)
        if (route_match(route, path)) return true;
    return false;
}

bool is_quiz_path(std::string_view path, std::string_view prefix) {
    return path == prefix || (starts_with(path, prefix) && path.size() > prefix.size() && path[prefix.size()] == '/');
}

bool is_local_api(std::string_view path) {
    return path == "/v1/repositories" || segment(path, "/v1/repositories/", "/changes")
        || segment(path, "/v1/repositories/", "/releases") || segment(path, "/v1/repositories/", "/release-state")
        || segment(path, "/v1/repositories/", "/notify") || path == "/v1/local-prs"
        || starts_with(path, "/v1/local-prs/") || path == "/v1/test-workflow" || path == "/v1/review-work"
        || path == "/v1/service-versions" || is_cli_api(path) || is_quiz_path(path, "/v1/quizzes");
}

/** QUIZ_ID = ([a-z]+-[A-Za-z0-9._-]+) as a whole string. */
bool is_quiz_id(std::string_view id) {
    std::size_t i = 0;
    while (i < id.size() && id[i] >= 'a' && id[i] <= 'z') ++i;
    if (i == 0 || i >= id.size() || id[i] != '-') return false;
    if (i + 1 >= id.size()) return false;
    for (std::size_t j = i + 1; j < id.size(); ++j) {
        const char c = id[j];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'
            || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

/** `/${QUIZ_ID}${suffix}` */
std::optional<std::string> quiz_segment(std::string_view path, std::string_view suffix) {
    auto id = segment(path, "/", suffix);
    if (!id || !is_quiz_id(*id)) return std::nullopt;
    return id;
}

// ---------------------------------------------------------------------------------------------
// URLs.

struct RequestUrl {
    std::string pathname;
    std::string search;
};

/** new URL(target, base); nullopt where it throws. */
std::optional<RequestUrl> request_url(std::string_view target, const std::string& base_text) {
    const auto base = lapilli::url::parse(base_text);
    if (!base) return std::nullopt;
    const auto url = lapilli::url::resolve(target, *base);
    if (!url) return std::nullopt;
    return RequestUrl{url->pathname, url->search};
}

lapilli::url::QueryList query_of(const std::string& search) {
    return lapilli::url::parse_query(search.empty() ? std::string_view() : std::string_view(search).substr(search[0] == '?' ? 1 : 0));
}

Json nullable(const std::optional<std::string>& value) { return value ? Json(*value) : Json(nullptr); }

Json string_array(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const auto& value : values) out.push_back(value);
    return out;
}

bool header_equals(const std::optional<std::string>& value, std::string_view text) { return value && *value == text; }

} // namespace

// -------------------------------------------------------------------------------------------------
// auth.mjs, pr-list-cache.mjs, publication-state.mjs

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

Json deferred_publications(const Json* pull_requests) {
    Json out = Json::array();
    if (pull_requests == nullptr) return out;
    if (!pull_requests->is_array()) js::throw_type_error("pullRequests.filter is not a function");
    const auto field = [](const Json& pr, const char* key) {
        const Json* value = js::get(&pr, key);
        return js::nullish(value) ? Json(nullptr) : *value;
    };
    for (const Json& pr : *pull_requests) {
        if (!pr.is_object() || !js::equals(js::get(&pr, "publication"), "deferred")) continue;
        Json item = Json::object();
        const Json* repository = js::get(&pr, "repository");
        item["repository"] = repository == nullptr ? undefined_value() : *repository;
        item["number"] = field(pr, "number");
        const Json* title = js::get(&pr, "title");
        item["title"] = js::nullish(title) ? Json("") : *title;
        item["mergeCommitSha"] = field(pr, "mergeCommitSha");
        item["reason"] = field(pr, "deferredPublishReason");
        item["mergedAt"] = field(pr, "mergedAt");
        out.push_back(std::move(item));
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        const Json& left = a["mergedAt"];
        const Json& right = b["mergedAt"];
        if (left.is_null()) return false;
        if (right.is_null()) return true;
        return js::to_string(&left) < js::to_string(&right);
    });
    return out;
}

namespace {

const Json* report_version_of(const Json& pull_request) {
    const Json* version = js::get(&pull_request, "reviewReportVersion");
    if (!js::nullish(version)) return version;
    const Json* report = js::get(&pull_request, "reviewReport");
    const Json* nested = js::get(report, "version");
    return js::nullish(nested) ? nullptr : nested;
}

Json value_or_null(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return js::nullish(value) ? Json(nullptr) : *value;
}

Json value_or_undefined(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return value == nullptr ? undefined_value() : *value;
}

Json summary_projection(const Json& pr) {
    Json out = Json::object();
    out["id"] = value_or_undefined(pr, "id");
    out["number"] = value_or_undefined(pr, "number");
    out["repository"] = value_or_undefined(pr, "repository");
    out["title"] = value_or_undefined(pr, "title");
    out["status"] = value_or_undefined(pr, "status");
    out["checkStatus"] = value_or_undefined(pr, "checkStatus");
    out["reviewLane"] = value_or_null(pr, "reviewLane");
    out["headSha"] = value_or_undefined(pr, "headSha");
    const Json* version = report_version_of(pr);
    out["reviewReportVersion"] = version == nullptr ? Json(nullptr) : *version;
    out["mergeCommitSha"] = value_or_null(pr, "mergeCommitSha");
    out["externalVerification"] = value_or_null(pr, "externalVerification");
    out["createdAt"] = value_or_undefined(pr, "createdAt");
    out["updatedAt"] = value_or_undefined(pr, "updatedAt");
    out["decision"] = value_or_undefined(pr, "decision");
    return out;
}

Json full_projection(const Json& pr) {
    Json out = Json::object();
    for (const auto& [key, value] : pr.items())
        if (key != "reviewReport") out[key] = value;
    const Json* version = report_version_of(pr);
    out["reviewReportVersion"] = version == nullptr ? Json(nullptr) : *version;
    return out;
}

const Json* map_get(const Json& map, const Json* key) {
    const Json* entries = js::get(&map, "$map");
    if (!js::is_array(entries)) return nullptr;
    for (const Json& entry : *entries) {
        if (entry.is_array() && entry.size() == 2 && key != nullptr && js::strict_equals(&entry[0], key)) return &entry[1];
    }
    return nullptr;
}

bool keep_state(const Json& pr, const std::string& state) {
    return state == "all" || js::equals(js::get(&pr, "status"), state);
}

} // namespace

std::string list_response_body(const Json& pull_requests, const std::string& view, const std::string& state,
                               bool include_review_report, const Json& reports) {
    Json projected = Json::array();
    for (const Json& pr : pull_requests) {
        if (!keep_state(pr, state)) continue;
        if (view == "summary") {
            projected.push_back(summary_projection(pr));
        } else if (include_review_report) {
            const Json* stored = map_get(reports, js::get(&pr, "id"));
            const Json* report = js::nullish(stored) ? js::get(&pr, "reviewReport") : stored;
            // `{ ...rest, reviewReport }` keeps reviewReport where the record had it.
            Json out = Json::object();
            for (const auto& [key, value] : pr.items()) {
                if (key == "reviewReportVersion") continue;
                if (key == "reviewReport") {
                    if (report != nullptr) out["reviewReport"] = *report;
                    continue;
                }
                out[key] = value;
            }
            if (report != nullptr && !out.contains("reviewReport")) out["reviewReport"] = *report;
            projected.push_back(std::move(out));
        } else {
            projected.push_back(full_projection(pr));
        }
    }
    Json body = Json::object();
    body["pullRequests"] = std::move(projected);
    prune(body);
    return lapilli::json::stringify(body);
}

std::string ListResponseCache::render(const std::string& source, const std::string& key,
                                      const std::function<std::string()>& build) {
    std::lock_guard lock(mutex_);
    if (source.empty() || source != source_) {
        bodies_.clear();
        source_ = source;
    }
    if (auto it = bodies_.find(key); it != bodies_.end()) return it->second;
    std::string body = build();
    if (!source.empty()) bodies_[key] = body;
    return body;
}

// -------------------------------------------------------------------------------------------------
// RequestRouter

RequestRouter::RequestRouter(Services& services, RequestHandlerOptions options)
    : services_(services), options_(std::move(options)), allowed_hosts_(config::read_allowed_hosts(options_.env)) {}

Json RequestRouter::call(std::string_view name, Json args, std::string* identity) {
    return services_.call(name, args, identity);
}

namespace {

Json args_of(std::initializer_list<Json> values) {
    Json out = Json::array();
    for (const Json& value : values) out.push_back(value);
    return out;
}

/** `value ?? fallback` */
Json or_default(Json value, Json fallback) {
    return value.is_discarded() || value.is_null() ? std::move(fallback) : std::move(value);
}

bool truthy_value(const Json& value) { return !value.is_discarded() && js::truthy(&value); }

/** A failure that brings its own 404 or 409 answer keeps it; any other is a 400. */
HttpResponse answer_failure(const Failure& failure) {
    if (failure.status && (*failure.status == 404 || *failure.status == 409) && truthy_value(failure.body)) {
        return send_json(static_cast<int>(*failure.status), failure.body);
    }
    return request_failed(failure);
}

/** resolveOwnVersion(env) */
std::string own_version(const cli::Env& env, const std::string& manifest) {
    for (const char* key : {"EXCUBITOR_SERVICE_VERSION", "REVISOR_SERVICE_VERSION", "npm_package_version"}) {
        const std::string value = js::trim(env.get(key).value_or(""));
        if (!value.empty()) return value;
    }
    const std::string fallback = js::trim(manifest);
    return fallback.empty() ? std::string("0.0.0+unversioned") : fallback;
}

/** resolveAnatomiaCli(folder): fs.access on <folder>/bin/anatomia.mjs. */
void resolve_anatomia_cli(const std::string& folder) {
    if (js::trim(folder).empty()) throw js::ThrownError("Error", "Anatomia folder is not configured");
    const std::string resolved = node_path::resolve({folder});
    const std::string cli_path = node_path::join({resolved, "bin", "anatomia.mjs"});
#ifdef _WIN32
    std::error_code ec;
    if (!std::filesystem::exists(lapilli::fs::from_utf8(cli_path), ec)) {
        throw js::ThrownError("Error", "ENOENT: no such file or directory, access '" + cli_path + "'");
    }
#else
    if (::access(cli_path.c_str(), F_OK) != 0) {
        const int code = errno;
        std::string text;
        switch (code) {
        case ENOENT: text = "ENOENT: no such file or directory"; break;
        case ENOTDIR: text = "ENOTDIR: not a directory"; break;
        case EACCES: text = "EACCES: permission denied"; break;
        case ELOOP: text = "ELOOP: too many symbolic links encountered"; break;
        case ENAMETOOLONG: text = "ENAMETOOLONG: name too long"; break;
        default: text = "EIO: i/o error"; break;
        }
        throw js::ThrownError("Error", text + ", access '" + cli_path + "'");
    }
#endif
    std::cerr << "[anatomia] anatomiaFolder resolved to " << lapilli::json::stringify(Json(resolved)) << "\n";
}

const std::set<std::string>& list_states() {
    static const std::set<std::string> states{"open", "merged", "closed", "all"};
    return states;
}

/** parseListIncludes(values): nullopt for an unknown name, else includeReviewReport. */
std::optional<bool> parse_list_includes(const std::vector<std::string>& values) {
    bool review_report = false;
    for (const auto& value : values) {
        std::size_t start = 0;
        while (true) {
            const std::size_t comma = value.find(',', start);
            const std::string name = js::trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (!name.empty()) {
                if (name != "reviewReport") return std::nullopt;
                review_report = true;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    return review_report;
}

/** `${value}` for a template literal. */
std::string template_text(const Json& value) {
    if (value.is_discarded()) return "undefined";
    return js::to_string(&value);
}

} // namespace

HttpResponse RequestRouter::list_response(ListResponseCache& cache, const std::string& search) {
    const auto query = query_of(search);
    const std::string view = lapilli::url::query_get(query, "view").value_or("full");
    const std::string state = lapilli::url::query_get(query, "state").value_or("all");
    const auto includes = parse_list_includes(lapilli::url::query_get_all(query, "include"));
    if ((view != "full" && view != "summary") || !list_states().count(state) || !includes) {
        return error_json(400, kListParamsError);
    }
    const bool include_review_report = *includes;
    std::string identity;
    const Json pull_requests = call("localPrService.listPullRequests", Json::array(), &identity);
    const std::string key = view + "|" + state + "|" + (include_review_report ? "reviewReport" : "");
    return send_serialized_json(200, cache.render(identity, key, [&] {
        if (!pull_requests.is_array()) js::throw_type_error("pullRequests.filter is not a function");
        Json reports = Json::object();
        if (include_review_report && view != "summary") {
            Json ids = Json::array();
            for (const Json& pr : pull_requests)
                if (keep_state(pr, state)) ids.push_back(value_or_null(pr, "id"));
            Json read = services_.has("localPrService.readReviewReports")
                ? call("localPrService.readReviewReports", args_of({ids}))
                : undefined_value();
            if (!read.is_discarded() && !read.is_null()) reports = std::move(read);
        }
        return list_response_body(pull_requests, view, state, include_review_report, reports);
    }));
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

std::optional<HttpResponse> RequestRouter::handle_cli_api(HttpRequest& request, const std::string& pathname) {
    for (const auto& route : kCliRoutes) {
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

std::optional<HttpResponse> RequestRouter::handle_chains(const HttpRequest& request, const std::string& pathname,
                                                         const std::string& search) {
    constexpr std::string_view prefix = "/api/chains/";
    constexpr std::string_view cancel = "/cancel";
    if (!options_.chains.read || !pathname.starts_with(prefix)) return std::nullopt;
    std::string_view rest = std::string_view(pathname).substr(prefix.size());
    const bool cancels = request.method == "POST" && rest.ends_with(cancel);
    if (cancels) rest.remove_suffix(cancel.size());
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos || (!cancels && request.method != "GET")) return std::nullopt;
    const std::string_view chain = rest.substr(0, slash);
    const std::string_view call = rest.substr(slash + 1);
    if (cancels) return send_answer(options_.chains.cancel(chain, call, request.body));
    return send_answer(options_.chains.read(chain, call, std::string_view(search).substr(search.empty() ? 0 : 1)));
}

HttpResponse RequestRouter::handle_ui(HttpRequest& request) {
    const auto host_header = request.header("host");
    std::vector<std::string> allowed;
    {
        std::lock_guard lock(allowed_hosts_mutex_);
        allowed = allowed_hosts_;
    }
    if (!host_header || !logic::is_allowed_host(*host_header, allowed)) {
        return error_json(403, "Host is not allowed. Configure it from a loopback address first.");
    }
    const auto url = request_url(request.url.empty() ? std::string("/") : request.url, "http://" + *host_header);
    if (!url) return error_json(400, "Invalid URL");
    const std::string& pathname = url->pathname;
    const std::string& method = request.method;
    const cli::Env& env = options_.env;
    // AIFormat RULE_SRE.md §2: the same three fields in every service, answered without reading a file.
    // Node has no such path. /health keeps its answer for the readers of `status` and `configured`.
    if (method == "GET" && pathname == "/api/health") {
        Json body = Json::object();
        body["ok"] = true;
        body["service"] = "revisor";
        body["version"] = own_version(env, options_.manifest_version);
        return send_json(200, std::move(body));
    }
    if (method == "GET" && pathname == "/health") {
        Json body = Json::object();
        body["ok"] = true;
        body["service"] = "revisor";
        body["version"] = own_version(env, options_.manifest_version);
        try {
            const Json settings = config::read_settings(env);
            const bool configured = js::truthy(js::get(&settings, "anatomiaFolder")) && config::has_workflow_token(env)
                && config::has_github_app_credentials(env);
            body["status"] = "ok";
            body["configured"] = configured;
            return send_json(200, std::move(body));
        } catch (...) {
            const Failure failure = failure_of(std::current_exception());
            body["ok"] = false;
            body["status"] = "error";
            body["configured"] = false;
            body["error"] = message_or(failure, "Configuration is unreadable.");
            return send_json(503, std::move(body));
        }
    }
    if (method == "GET" && options_.render_page) {
        if (auto page = options_.render_page(pathname, options_.session_token)) {
            const std::string& token = options_.session_token;
            return send(200, "text/html; charset=utf-8", std::move(*page),
                        {{"Content-Security-Policy", "default-src 'self'; script-src 'nonce-" + token
                                                         + "'; style-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'"}});
        }
    }
    if (options_.session_token.empty() || !header_equals(request.header("x-revisor-session"), options_.session_token)) {
        return error_json(403, "Invalid UI session.");
    }
    try {
        if (auto handled = handle_quiz(request, pathname, url->search, "/api/quizzes")) return std::move(*handled);
        const auto query = query_of(url->search);
        const auto settings_body = [&](Json settings) {
            Json out = Json::object();
            out["settings"] = std::move(settings);
            {
                std::lock_guard lock(allowed_hosts_mutex_);
                out["allowedHosts"] = string_array(allowed_hosts_);
            }
            out["workflowTokenConfigured"] = config::has_workflow_token(env);
            out["githubAppConfigured"] = config::has_github_app_credentials(env);
            return out;
        };
        if (method == "GET" && pathname == "/api/settings") return send_json(200, settings_body(config::read_settings(env)));
        if (method == "PUT" && pathname == "/api/settings") {
            const Json body = read_json_body(request);
            if (js::get_strict(&body, "allowedHosts", "body.allowedHosts") != nullptr) {
                throw js::ThrownError("Error", "Allowed hosts are saved from PUT /api/settings/allowed-hosts.");
            }
            resolve_anatomia_cli(config::resolve_tool_folder(js::get(&body, "anatomiaFolder"), env));
            Json settings = config::write_settings(&body, env);
            const Json* token = js::get(&body, "workflowToken");
            if (js::is_string(token) && !js::trim(token->get_ref<const std::string&>()).empty()) {
                config::write_workflow_token(token, env);
            }
            const Json* remove_app = js::get(&body, "removeGitHubApp");
            const Json* private_key = js::get(&body, "githubAppPrivateKey");
            if (remove_app != nullptr && remove_app->is_boolean() && remove_app->get<bool>()) {
                config::remove_github_app_credentials(env);
            } else if (js::is_string(private_key) && !js::trim(private_key->get_ref<const std::string&>()).empty()) {
                const Json* app_id = js::get(&body, "githubAppId");
                config::write_github_app_credentials(js::nullish(app_id) ? std::string() : js::to_string(app_id),
                                                     private_key->get_ref<const std::string&>(), env);
            }
            return send_json(200, settings_body(std::move(settings)));
        }
        if (method == "PUT" && pathname == "/api/settings/allowed-hosts") {
            const Json body = read_json_body(request);
            auto hosts = config::write_allowed_hosts(js::get_strict(&body, "allowedHosts", "body.allowedHosts"), env);
            Json out = object_of({{"allowedHosts", string_array(hosts)}});
            {
                std::lock_guard lock(allowed_hosts_mutex_);
                allowed_hosts_ = std::move(hosts);
            }
            return send_json(200, std::move(out));
        }
        if (method == "GET" && pathname == "/api/jobs") return send_json(200, call("queue.state"));
        if (method == "GET" && pathname == "/api/review-work") return send_json(200, review_work());
        if (method == "GET" && pathname == "/api/repositories") {
            return send_json(200, object_of({{"repositories", call("localPrService.listRepositories")}}));
        }
        if (method == "GET" && pathname == "/api/releases") {
            Json projects = call("releaseService.listProjects");
            const Json pull_requests = call("localPrService.listPullRequests");
            Json pending = pull_requests.is_discarded() ? deferred_publications(nullptr) : deferred_publications(&pull_requests);
            return send_json(200, object_of({{"projects", projects}, {"pendingPublishes", pending}}));
        }
        if (auto id = segment(pathname, "/api/releases/", "/initialize"); method == "POST" && id) {
            const Json body = read_json_body(request);
            const Json input = validate_version_initialization(&body);
            Json project = call("releaseService.initialize", args_of({decode_component(*id), input["version"]}));
            return send_json(200, object_of({{"project", project}}));
        }
        if (auto id = segment(pathname, "/api/releases/", "/publish"); method == "POST" && id) {
            const std::string repository = decode_component(*id);
            const Json body = read_json_body(request);
            Json result = call("releaseService.release", args_of({repository, validate_manual_release(&body)}));
            return send_json(200, object_of({{"release", result}}));
        }
        if (method == "POST" && pathname == "/api/repositories") {
            const Json body = read_json_body(request);
            Json repository = call("localPrService.registerRepository", args_of({logic::validate_repository_registration(&body)}));
            return send_json(201, object_of({{"repository", repository}}));
        }
        if (method == "GET" && pathname == "/api/local-prs") return list_response(ui_lists_, url->search);
        if (method == "POST" && pathname == "/api/local-prs") {
            const Json body = read_json_body(request);
            Json pull_request = call("localPrService.submitPullRequest", args_of({logic::validate_pull_request_submission(&body)}));
            return send_json(202, object_of({{"pullRequest", pull_request}}));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/verification"); method == "POST" && id) {
            return record_verification(request, *id);
        }
        if (method == "GET" && pathname == "/api/test-workflow") {
            return send_json(200, object_of({{"products", call("localPrService.testWorkflowProducts")}}));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/files"); method == "GET" && id) {
            if (!services_.has("pullRequestDiffs")) throw js::ThrownError("Error", "Pull-request diff reader is unavailable.");
            return send_json(200, call("pullRequestDiffs.files", args_of({decode_component(*id)})));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/diff"); method == "GET" && id) {
            if (!services_.has("pullRequestDiffs")) throw js::ThrownError("Error", "Pull-request diff reader is unavailable.");
            return send_json(200, call("pullRequestDiffs.fileDiff",
                                       args_of({decode_component(*id), nullable(lapilli::url::query_get(query, "path"))})));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/merge"); method == "POST" && id) {
            return send_json(200, object_of({{"pullRequest", call("localPrService.mergePullRequest",
                                                                  args_of({decode_component(*id)}))}}));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/close"); method == "POST" && id) {
            Json body;
            try {
                body = read_json_body(request);
            } catch (...) {
                body = nullptr;
            }
            const Json* reason = js::get(&body, "reason");
            Json options = object_of({{"reason", js::is_string(reason) ? *reason : Json(nullptr)}});
            return send_json(200, object_of({{"pullRequest", call("localPrService.closePullRequest",
                                                                  args_of({decode_component(*id), options}))}}));
        }
        if (auto handled = handle_chains(request, pathname, url->search)) return std::move(*handled);
        if (auto id = segment(pathname, "/api/local-prs/", "/retry"); method == "POST" && id) {
            const Json body = read_json_body(request, true);
            if (options_.chains.start_review && js::get(&body, "ctx") != nullptr) {
                return send_answer(options_.chains.start_review(decode_component(*id), request.body));
            }
            const Json retry_options = logic::validate_review_retry(&body);
            return send_json(202, object_of({{"pullRequest", call("localPrService.retryPullRequest",
                                                                  args_of({decode_component(*id), retry_options}))}}));
        }
        if (auto id = segment(pathname, "/api/local-prs/", "/fast-lane"); method == "POST" && id) {
            return send_json(200, object_of({{"pullRequest", call("localPrService.promotePullRequest",
                                                                  args_of({decode_component(*id)}))}}));
        }
        if (auto id = segment(pathname, "/api/local-prs/", ""); method == "GET" && id) {
            Json pull_request = call("localPrService.getPullRequest", args_of({decode_component(*id)}));
            if (!truthy_value(pull_request)) return error_json(404, "Local PR was not found.");
            return send_json(200, object_of({{"pullRequest", pull_request}}));
        }
        return error_json(404, "Not found.");
    } catch (...) {
        return answer_failure(failure_of(std::current_exception()));
    }
}

// -------------------------------------------------------------------------------------------------
// pr-websocket.mjs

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
