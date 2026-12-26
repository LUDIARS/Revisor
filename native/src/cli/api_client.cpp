// Domain: ui-http-boundary
#include "cli/api_client.hpp"

#include "cli/catalog.hpp"
#include "cli/config_store.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "common/js_string.hpp"
#include "lapilli/http/client.hpp"
#include "lapilli/url.hpp"

#include <cmath>

namespace revisor::cli {
namespace {

constexpr std::size_t kMaxResponseBytes = 64u * 1024u * 1024u;

std::string unavailable_message(const std::string& origin) {
    return "Revisor サーバ (" + origin + ") に届きません。CLI と hook は状態 DB を直接開かず、"
           "サーバの API を通して読み書きします。Excubitor で Revisor を起動してから再実行してください。";
}

std::string error_message(const Json& body, int status) {
    const Json* error = js::get(&body, "error");
    if (js::is_string(error)) return error->get<std::string>();
    const Json* message = js::get(error, "message");
    if (js::is_string(message)) return message->get<std::string>();
    return "Revisor API returned HTTP " + std::to_string(status) + ".";
}

} // namespace

std::string workflow_authorization(const Env& env) {
    try {
        return "Bearer " + config::read_workflow_token(env);
    } catch (const std::exception& error) {
        const bool undecryptable = std::string(error.what()).find("could not be decrypted") != std::string::npos;
        const std::string reason =
            undecryptable ? "Revisor のローカル設定にある workflow トークンを復号できません (鍵ファイルが設定と対応していない可能性があります)"
                          : "Revisor のローカル設定に workflow トークンが設定されていません";
        throw CliError(reason
                       + "。常駐中の Revisor と同じ設定 (REVISOR_CONFIG_PATH / REVISOR_KEY_PATH) を参照する環境で実行するか、"
                         "Revisor の設定画面で workflow トークンを設定してから再実行してください。");
    }
}

ApiClient::ApiClient(Env env, std::optional<std::string> base_url) : env_(std::move(env)), base_(std::move(base_url)) {}

const std::string& ApiClient::base() {
    if (!base_) {
        base_ = "http://127.0.0.1:"
                + std::to_string(catalog::resolve_managed_service_port(executable_directory(), env_, "revisor"));
    }
    return *base_;
}

Json ApiClient::get(const std::string& path, const ApiCallOptions& options) { return call("GET", path, nullptr, options); }
Json ApiClient::post(const std::string& path, const Json& body, const ApiCallOptions& options) {
    return call("POST", path, &body, options);
}
Json ApiClient::patch(const std::string& path, const Json& body, const ApiCallOptions& options) {
    return call("PATCH", path, &body, options);
}

Json ApiClient::call(const std::string& method, const std::string& path, const Json* body, const ApiCallOptions& options) {
    const auto base_url = lapilli::url::parse(base());
    std::optional<lapilli::url::Url> url = base_url ? lapilli::url::resolve(path, *base_url) : std::nullopt;
    if (!url) js::throw_type_error("Invalid URL");
    if (url->protocol != "http:" || url->hostname != "127.0.0.1" || !url->username.empty() || !url->password.empty()) {
        throw CliError("The Revisor API client only talks to plain loopback HTTP.");
    }
    if (!options.query.empty()) {
        lapilli::url::QueryList params = lapilli::url::parse_query(url->search);
        for (const auto& pair : options.query) params.push_back(pair);
        url->search = "?" + lapilli::url::serialize_query(params);
    }
    lapilli::http::ClientRequest request;
    request.method = method;
    request.url = url->href();
    request.headers.emplace_back("accept", "application/json");
    if (body != nullptr) request.headers.emplace_back("content-type", "application/json");
    if (method != "GET" || options.authenticated) request.headers.emplace_back("authorization", workflow_authorization(env_));
    if (body != nullptr) request.body = lapilli::json::stringify(*body);
    request.redirect = lapilli::http::RedirectMode::manual;
    request.timeout = options.timeout;
    request.connect_timeout = options.timeout;
    request.max_body = kMaxResponseBytes;
    lapilli::http::FetchFailure failure;
    const auto response = lapilli::http::try_fetch(request, &failure);
    if (!response) {
        using Kind = lapilli::http::FetchErrorKind;
        switch (failure.kind) {
        case Kind::timeout:
            throw CliError("Revisor API " + method + " " + url->pathname + " did not answer within "
                           + js::number_to_string(js::math_round(static_cast<double>(options.timeout.count()) / 1000))
                           + " seconds.");
        case Kind::too_large: throw CliError("Revisor API response is too large.");
        case Kind::connect:
        case Kind::dns:
        case Kind::protocol: throw ServerUnavailableError(unavailable_message(url->origin()));
        default: throw CliError(failure.message);
        }
    }
    const std::string text = js::decode_utf8_lossy(response->body);
    Json parsed;
    const bool ok = response->status >= 200 && response->status < 300;
    if (!text.empty()) {
        try {
            parsed = parse_js_json(text);
        } catch (const CliError&) {
            if (ok) throw CliError("Revisor API returned a body that is not JSON.");
            parsed = Json();
        }
    }
    if (ok) return parsed;
    throw ApiError(error_message(parsed, response->status), response->status, parsed);
}

} // namespace revisor::cli
