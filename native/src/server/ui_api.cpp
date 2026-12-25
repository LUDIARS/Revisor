// Domain: ui-http-boundary
#include "server/request_handler.hpp"

#include "cli/config_store.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/url.hpp"
#include "logic/host_policy.hpp"
#include "logic/local_contracts.hpp"
#include "server/contracts.hpp"
#include "server/json_values.hpp"
#include "server/request_routes.hpp"
#include "server/responses.hpp"

#include <cerrno>
#include <filesystem>
#include <iostream>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace revisor::server {

namespace config = cli::config;

using namespace detail;

namespace {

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

HttpResponse send_answer(JsonAnswer answer) { return send_serialized_json(answer.status, std::move(answer.body)); }

} // namespace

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
            if (options_.chains.current)
                if (const auto chain = options_.chains.current(js::to_string(js::get(&pull_request, "id")))) pull_request["reviewChain"] = *chain;
            return send_json(200, object_of({{"pullRequest", pull_request}}));
        }
        return error_json(404, "Not found.");
    } catch (...) {
        return answer_failure(failure_of(std::current_exception()));
    }
}

} // namespace revisor::server
