// Domain: ui-http-boundary
// The HTTP routing of src/server.mjs (createRequestHandler: the loopback /v1 API),
// src/server-cli-api.mjs (the CLI / hook API), src/ui-server.mjs (pages, /health, /api),
// src/quiz-http.mjs (both quiz mounts) and src/pr-websocket.mjs (the /v1/pr-events upgrade).
//
// Every service the Node handler calls goes through `Services`, so the same routing runs on
// the real native services (stage 4d) and, in tests, on a harness that answers each call the
// way the Node handler's fakes do (native/tests/parity/http-parity.mjs).
#pragma once

#include "cli/context.hpp"
#include "lapilli/json.hpp"
#include "server/http_server.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::server {

using lapilli::Json;

/** `undefined`: a discarded Json. JSON.stringify drops it as an object member. */
Json undefined_value();
bool is_undefined(const Json& value);
/** Drops undefined object members (what JSON.stringify leaves out). */
void strip_undefined(Json& value);

/**
 * A value a service threw. `name` is the constructor (Error, RevisorError, QuizRequestError,
 * HandoffTransitionConflictError ...); `is_error` is `instanceof Error`. `status` and `body`
 * are the thrown object's own fields, which some routes answer with.
 */
class ServiceError : public std::runtime_error {
public:
    ServiceError(std::string name, const std::string& message, bool is_error = true)
        : std::runtime_error(message), name_(std::move(name)), is_error_(is_error) {}
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    [[nodiscard]] bool is_error() const noexcept { return is_error_; }
    std::optional<double> status;
    /** One of common/failure_code.hpp, or empty: the response's `code`. */
    std::string code;
    /** discarded when the error has no body. */
    Json body = undefined_value();

private:
    std::string name_;
    bool is_error_;
};

/**
 * The services the Node handler reaches. Names are the JavaScript paths ("localPrService.
 * getPullRequest", "localPrService.store.listRepositories", "quizService.list" ...). `args` is
 * the argument list (its length is the call's arity). A result of undefined is a discarded
 * Json; a Map is {"$map": [[key, value], ...]}.
 */
class Services {
public:
    virtual ~Services() = default;
    /** Whether the optional member exists (`localPrService.store?.`, `reviewWorkers?.` ...). */
    [[nodiscard]] virtual bool has(std::string_view name) = 0;
    /**
     * Calls `name(...args)`. `identity`, when not null, receives a token that is equal for two
     * results that are the same object (the list caches key on the array the store returned);
     * empty means "never the same".
     */
    virtual Json call(std::string_view name, const Json& args, std::string* identity = nullptr) = 0;
};

/** The status and the JSON body of an answer that is already written. */
struct JsonAnswer {
    int status = 200;
    std::string body;
};

/** The chains of the pages (chain/review_chains.hpp). Node has none. Empty members: the paths do not exist. */
struct ChainPort {
    /** POST /api/local-prs/:id/retry when the body has a `ctx`. */
    std::function<JsonAnswer(const std::string& local_pr_id, const std::string& body)> start_review;
    /** GET /api/chains/:chain/:call */
    std::function<JsonAnswer(std::string_view chain, std::string_view call, std::string_view query)> read;
    /** POST /api/chains/:chain/:call/cancel */
    std::function<JsonAnswer(std::string_view chain, std::string_view call, const std::string& body)> cancel;
    /** The chain of the PR's review that is under way: `reviewChain` of GET /api/local-prs/:id. */
    std::function<std::optional<std::string>(const std::string& local_pr_id)> current;
};

/**
 * What GET /v1/state/… answers (wire/state_http.hpp), given the query without its `?`. Node has none. Empty members: the
 * paths do not exist.
 */
struct StatePort {
    /** GET /v1/state/wait: may take as long as state.wait. */
    std::function<JsonAnswer(std::string_view query)> wait;
    /** GET /v1/state/local-prs */
    std::function<JsonAnswer(std::string_view query)> list;
};

struct RequestHandlerOptions {
    cli::Env env;
    std::string cwd;
    std::string session_token;
    /** package.json "version" this binary was built from (resolveOwnVersion's fallback). */
    std::string manifest_version;
    /** The page for a pathname of PAGES ("/", "/dashboard" ...), rendered with the session token. */
    std::function<std::optional<std::string>(std::string_view pathname, const std::string& token)> render_page;
    ChainPort chains;
    StatePort state;
};

/**
 * ListResponseCache: list bodies kept while the store returns the same array.
 * Thread-safety: thread-safe. `build` runs under the lock and must not call render() on the same cache.
 */
class ListResponseCache {
public:
    std::string render(const std::string& source, const std::string& key, const std::function<std::string()>& build);

private:
    std::mutex mutex_;
    std::string source_;
    std::map<std::string, std::string> bodies_;
};

class RequestRouter {
public:
    /** Throws as createUiRequestHandler does when the allowed hosts cannot be read. */
    RequestRouter(Services& services, RequestHandlerOptions options);

    /** The request listener (server.mjs createRequestHandler). */
    HttpResponse handle(HttpRequest& request);
    /** The "upgrade" listener (pr-websocket.mjs attachPrWebSocket). */
    UpgradeAnswer upgrade(const HttpRequest& request);
    /** The UI listener alone (ui-server.mjs createUiRequestHandler). */
    HttpResponse handle_ui(HttpRequest& request);

private:
    HttpResponse handle_api(HttpRequest& request, const std::string& host, const std::string& pathname,
                            const std::string& search);
    /**
     * POST /v1/local-prs/:id/verification (the workflow token) and /api/local-prs/:id/verification (the page's
     * session token): an accepted Augur run on the PR's current head.
     */
    HttpResponse record_verification(HttpRequest& request, const std::string& encoded_id);
    std::optional<HttpResponse> handle_cli_api(HttpRequest& request, const std::string& pathname);
    std::optional<HttpResponse> handle_state(const HttpRequest& request, const std::string& pathname, const std::string& search);
    std::optional<HttpResponse> handle_chains(const HttpRequest& request, const std::string& pathname, const std::string& search);
    std::optional<HttpResponse> handle_quiz(HttpRequest& request, const std::string& pathname,
                                            const std::string& search, std::string_view prefix);
    HttpResponse list_response(ListResponseCache& cache, const std::string& search);

    Json call(std::string_view name, Json args = Json::array(), std::string* identity = nullptr);
    Json registered_repository(const std::string& identifier);
    Json registered_repository_ignoring_case(const std::string& identifier);
    Json review_work();
    void open_handoff_ledger();

    Services& services_;
    RequestHandlerOptions options_;
    ListResponseCache api_lists_;
    ListResponseCache ui_lists_;
    std::mutex allowed_hosts_mutex_;
    std::vector<std::string> allowed_hosts_;
};

/** bearerToken(value): the token of "Bearer <token>", or nullopt. */
std::optional<std::string> bearer_token(const std::optional<std::string>& value);
/** tokenMatches(expected, supplied): equal UTF-8 bytes, compared in constant time. */
bool token_matches(std::string_view expected, const std::optional<std::string>& supplied);
/** deferredPublications(pullRequests). */
Json deferred_publications(const Json* pull_requests);
/** toLocalPrSummary(pullRequest): the row of view=summary. A member the record lacks is undefined. */
Json pull_request_summary(const Json& pr);
/** renderListResponse's body: the list filtered by state and projected for the view. */
std::string list_response_body(const Json& pull_requests, const std::string& view, const std::string& state,
                               bool include_review_report, const Json& reports);

} // namespace revisor::server
