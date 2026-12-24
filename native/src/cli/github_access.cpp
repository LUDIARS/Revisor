// Domain: remote-publication
#include "cli/github_access.hpp"

#include "cli/config_store.hpp"
#include "cli/git.hpp"
#include "cli/push_guard.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/http/client.hpp"
#include "lapilli/url.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <memory>

namespace revisor::cli {
namespace {

constexpr const char* kApiVersion = "2026-03-10";
constexpr const char* kApiUrl = "https://api.github.com";

struct RepositoryParts {
    std::string owner;
    std::string name;
};

/** const [owner, name, extra] = String(repository).split("/") with the same validity test. */
std::optional<RepositoryParts> split_repository(const std::string& text) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const auto slash = text.find('/', start);
        parts.push_back(text.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    const std::string owner = parts[0];
    const std::string name = parts.size() > 1 ? parts[1] : "";
    const std::string extra = parts.size() > 2 ? parts[2] : "";
    if (owner.empty() || name.empty() || !extra.empty()) return std::nullopt;
    return RepositoryParts{owner, name};
}

std::string repository_path(const std::string& repository) {
    const auto parts = split_repository(repository);
    if (!parts) throw CliError("Invalid GitHub repository '" + repository + "'.");
    return lapilli::url::encode_uri_component(parts->owner) + "/" + lapilli::url::encode_uri_component(parts->name);
}

struct GitHubResponse {
    int status = 0;
    Json body;
};

GitHubResponse github_request(const std::string& method, const std::string& path, const std::string& token,
                              const Json* body, std::initializer_list<int> expected) {
    lapilli::http::ClientRequest request;
    request.method = method;
    request.url = std::string(kApiUrl) + path;
    request.headers.emplace_back("Accept", "application/vnd.github+json");
    request.headers.emplace_back("Authorization", "Bearer " + token);
    request.headers.emplace_back("Content-Type", "application/json");
    request.headers.emplace_back("X-GitHub-Api-Version", kApiVersion);
    request.user_agent = "LUDIARS-Revisor";
    if (body != nullptr) request.body = lapilli::json::stringify(*body);
    request.timeout = std::chrono::milliseconds(15000);
    request.connect_timeout = std::chrono::milliseconds(15000);
    lapilli::http::FetchFailure failure;
    const auto response = lapilli::http::try_fetch(request, &failure);
    if (!response) throw CliError("GitHub API " + method + " " + path + " failed.");
    const std::string text = js::decode_utf8_lossy(response->body);
    Json value = Json::object();
    if (!text.empty()) {
        try {
            value = parse_js_json(text);
        } catch (const std::exception&) {
            throw CliError("GitHub API " + method + " " + path + " returned invalid JSON (" + std::to_string(response->status)
                           + ").");
        }
    }
    bool ok = false;
    for (int status : expected) ok = ok || status == response->status;
    if (!ok) {
        const Json* message = js::get_strict(&value, "message", "value");
        const std::string suffix = message != nullptr && message->is_string() ? ": " + message->get<std::string>() : "";
        throw GitHubApiError("GitHub API " + method + " " + path + " returned " + std::to_string(response->status) + suffix,
                             response->status, path);
    }
    return {response->status, std::move(value)};
}

bool parses_as_date(const Json* value) {
    if (value == nullptr || !value->is_string()) return false;
    static const js::JsRegex iso(
        "^[+-]?\\d{4,6}(?:-\\d{2}(?:-\\d{2})?)?(?:T\\d{2}:\\d{2}(?::\\d{2}(?:\\.\\d+)?)?(?:Z|[+-]\\d{2}:\\d{2})?)?$");
    return iso.test(value->get<std::string>());
}

struct IssuedToken {
    std::string token;
    std::optional<double> expires_ms;
};

/** Date.parse of an expires_at GitHub writes: YYYY-MM-DDTHH:MM:SS[.fff](Z|±HH:MM); nullopt otherwise. */
std::optional<double> parse_expiry_ms(const std::string& text) {
    const auto digits = [&](std::size_t at, std::size_t count) -> int {
        if (at + count > text.size()) return -1;
        int out = 0;
        for (std::size_t i = at; i < at + count; ++i) {
            if (text[i] < '0' || text[i] > '9') return -1;
            out = out * 10 + (text[i] - '0');
        }
        return out;
    };
    const int year = digits(0, 4), month = digits(5, 2), day = digits(8, 2);
    const int hour = digits(11, 2), minute = digits(14, 2), second = digits(17, 2);
    if (year < 0 || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || minute < 0 || second < 0
        || text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':')
        return std::nullopt;
    std::size_t at = 19;
    double fraction = 0;
    if (text[at] == '.') {
        std::size_t end = at + 1;
        double scale = 100;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9') {
            fraction += (text[end] - '0') * scale;
            scale /= 10;
            ++end;
        }
        if (end == at + 1) return std::nullopt;
        at = end;
    }
    long long offset_minutes = 0;
    if (at < text.size() && text[at] == 'Z' && at + 1 == text.size()) {
    } else if (at + 6 == text.size() && (text[at] == '+' || text[at] == '-') && text[at + 3] == ':') {
        const int oh = digits(at + 1, 2), om = digits(at + 4, 2);
        if (oh < 0 || om < 0) return std::nullopt;
        offset_minutes = (text[at] == '-' ? -1 : 1) * (oh * 60LL + om);
    } else {
        return std::nullopt;
    }
    // days_from_civil (Howard Hinnant).
    const int y = month <= 2 ? year - 1 : year;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + static_cast<long long>(doe) - 719468;
    return static_cast<double>(((days * 24 + hour) * 60 + minute - offset_minutes) * 60 + second) * 1000.0 + fraction;
}

IssuedToken issue_installation_token(const config::GitHubAppCredentials& credentials, const Json* repository);

std::string installation_token(const config::GitHubAppCredentials& credentials, const Json* repository) {
    return issue_installation_token(credentials, repository).token;
}

IssuedToken issue_installation_token(const config::GitHubAppCredentials& credentials, const Json* repository) {
    if (repository == nullptr || !repository->is_string()) {
        js::throw_type_error(std::string("Cannot read properties of ") + (repository != nullptr && repository->is_null() ? "null" : "undefined")
                             + " (reading 'toLowerCase')");
    }
    const std::string name = repository->get<std::string>();
    const std::string jwt = create_app_jwt(credentials.app_id, credentials.private_key, now_millis());
    const GitHubResponse installation = github_request("GET", "/repos/" + repository_path(name) + "/installation", jwt, nullptr, {200});
    const Json* id = js::get_strict(&installation.body, "id", "installation");
    if (id == nullptr || !id->is_number() || std::floor(id->get<double>()) != id->get<double>()
        || !std::isfinite(id->get<double>())) {
        throw CliError("GitHub App installation was not found for " + name + ".");
    }
    Json permissions = Json::object();
    permissions["contents"] = "write";
    const Json* granted = js::get(&installation.body, "permissions");
    if (!js::nullish(granted) && js::equals(js::get(granted, "workflows"), "write")) permissions["workflows"] = "write";
    Json body = Json::object();
    const auto parts = split_repository(name);
    body["repositories"] = Json::array({parts ? parts->name : std::string()});
    body["permissions"] = permissions;
    const GitHubResponse issued = github_request(
        "POST", "/app/installations/" + js::number_to_string(id->get<double>()) + "/access_tokens", jwt, &body, {201});
    const Json* token = js::get_strict(&issued.body, "token", "issued");
    if (token == nullptr || !token->is_string() || token->get<std::string>().empty()) {
        throw CliError("GitHub returned an invalid installation token.");
    }
    const Json* expires_at = js::get(&issued.body, "expires_at");
    if (!parses_as_date(expires_at)) {
        throw CliError("GitHub returned an invalid installation-token expiry.");
    }
    return {token->get<std::string>(), parse_expiry_ms(expires_at->get<std::string>())};
}

} // namespace

bool is_installation_not_found(const std::exception& error) {
    if (const auto* api = dynamic_cast<const GitHubApiError*>(&error)) {
        const std::string& path = api->api_path();
        if (api->status() == 404 && path.size() >= 13 && path.compare(path.size() - 13, 13, "/installation") == 0) return true;
    }
    static const js::JsRegex message("\\/installation returned 404\\b");
    return message.test(error.what());
}

long long now_millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string iso_time(long long ms) {
    long long seconds_part = ms >= 0 ? ms / 1000 : -((-ms + 999) / 1000);
    const int millis = static_cast<int>(ms - seconds_part * 1000);
    const std::time_t seconds = static_cast<std::time_t>(seconds_part);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1,
                  utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, millis);
    return buffer;
}

std::string github_remote_url(const Json* repository) {
    const std::string text = js::to_string(repository);
    const auto parts = split_repository(text);
    if (!parts) throw CliError("Invalid GitHub repository '" + text + "'.");
    return "https://github.com/" + lapilli::url::encode_uri_component(parts->owner) + "/"
           + lapilli::url::encode_uri_component(parts->name) + ".git";
}

std::string create_app_jwt(const std::string& app_id, const std::string& private_key, long long now_ms) {
    const long long issued_at = static_cast<long long>(std::floor(static_cast<double>(now_ms) / 1000)) - 60;
    Json header = Json::object();
    header["alg"] = "RS256";
    header["typ"] = "JWT";
    Json payload = Json::object();
    payload["iat"] = issued_at;
    payload["exp"] = issued_at + 9 * 60;
    payload["iss"] = app_id;
    const std::string unsigned_part = lapilli::crypto::base64url_encode(lapilli::json::stringify(header)) + "."
                                      + lapilli::crypto::base64url_encode(lapilli::json::stringify(payload));
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(private_key.data(), static_cast<int>(private_key.size())),
                                                  &BIO_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr) : nullptr, &EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    std::size_t length = 0;
    if (!key || !context || EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1
        || EVP_DigestSign(context.get(), nullptr, &length, reinterpret_cast<const unsigned char*>(unsigned_part.data()),
                          unsigned_part.size()) != 1) {
        throw CliError("GitHub App JWT could not be signed.");
    }
    std::string signature(length, '\0');
    if (EVP_DigestSign(context.get(), reinterpret_cast<unsigned char*>(signature.data()), &length,
                       reinterpret_cast<const unsigned char*>(unsigned_part.data()), unsigned_part.size()) != 1) {
        throw CliError("GitHub App JWT could not be signed.");
    }
    signature.resize(length);
    return unsigned_part + "." + lapilli::crypto::base64url_encode(signature);
}

GitHubAppClient::GitHubAppClient(config::GitHubAppCredentials credentials) : credentials_(std::move(credentials)) {
    static const js::JsRegex kAppId("^\\d+$");
    if (!kAppId.test(credentials_.app_id)) js::throw_type_error("GitHub App id is required.");
    if (js::trim(credentials_.private_key).empty()) js::throw_type_error("GitHub App private key is required.");
}

std::string GitHubAppClient::installation_token(const std::string& repository) {
    constexpr double kRefreshMarginMs = 2 * 60'000;
    const std::string key = js::to_lower_case(repository);
    {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto cached = tokens_.find(key);
        if (cached != tokens_.end() && cached->second.second - kRefreshMarginMs > static_cast<double>(now_millis()))
            return cached->second.first;
    }
    const Json name(repository);
    const IssuedToken issued = issue_installation_token(credentials_, &name);
    if (issued.expires_ms) {
        std::lock_guard<std::mutex> guard(mutex_);
        tokens_[key] = {issued.token, *issued.expires_ms};
    }
    return issued.token;
}

Json GitHubAppClient::release_by_tag(const std::string& repository, const std::string& tag) {
    const std::string token = installation_token(repository);
    const GitHubResponse result = github_request(
        "GET", "/repos/" + repository_path(repository) + "/releases/tags/" + lapilli::url::encode_uri_component(tag), token,
        nullptr, {200, 404});
    return result.status == 404 ? Json(nullptr) : result.body;
}

Json GitHubAppClient::create_release(const std::string& repository, const Json& release) {
    const std::string token = installation_token(repository);
    return github_request("POST", "/repos/" + repository_path(repository) + "/releases", token, &release, {201}).body;
}

GitHubAccess resolve_github_access(const Json& repository, const Env& env) {
    const config::GitHubAppCredentials credentials = config::read_github_app_credentials(env);
    const Json* name = js::get(&repository, "repository");
    try {
        GitHubAccess access;
        access.reachable = true;
        access.token = installation_token(credentials, name);
        return access;
    } catch (const std::exception& error) {
        if (!is_installation_not_found(error)) throw;
        GitHubAccess access;
        access.reason = "The GitHub App is not installed for " + js::to_string(name) + ".";
        return access;
    }
}

std::string run_authenticated_git(const std::string& cwd, const Args& args, const std::string& token,
                                  const lapilli::process::EnvList& overlay, const std::vector<std::string>& remove,
                                  bool authorized_publication) {
    lapilli::process::EnvList env = overlay;
    const std::string header = lapilli::crypto::base64_encode("x-access-token:" + token);
    const auto set = [&](const std::string& name, const std::string& value) {
        for (auto& entry : env) {
            if (entry.first == name) {
                entry.second = value;
                return;
            }
        }
        env.emplace_back(name, value);
    };
    set("GIT_CONFIG_COUNT", "1");
    set("GIT_CONFIG_KEY_0", "http.https://github.com/.extraheader");
    set("GIT_CONFIG_VALUE_0", "Authorization: Basic " + header);
    set("GIT_TERMINAL_PROMPT", "0");
    std::vector<std::string> removed = remove;
    if (authorized_publication) {
        set("REVISOR_PUBLISHING", "1");
        set("ALLOW_MAIN_PUSH", "1");
        std::erase(removed, std::string("REVISOR_PUBLISHING"));
        std::erase(removed, std::string("ALLOW_MAIN_PUSH"));
    }
    const GitRun run = run_git(cwd, args, std::chrono::minutes(2), std::nullopt, &env, &removed);
    if (!run.ok) {
        const std::string err = js::trim(run.stderr_text);
        throw CliError("Authenticated git " + (args.empty() ? std::string() : args[0]) + " failed: "
                       + (err.empty() ? js::trim(run.stdout_text) : err));
    }
    return js::trim(run.stdout_text);
}

std::string assert_github_publish_remote_url(const std::string& remote_url, const std::string& repository) {
    const std::string value = js::trim(remote_url);
    const auto matches = [&](std::string path) {
        std::size_t start = 0;
        while (start < path.size() && path[start] == '/') ++start;
        std::size_t end = path.size();
        while (end > start && path[end - 1] == '/') --end;
        return js::to_lower_case(path.substr(start, end - start)) == js::to_lower_case(repository + ".git");
    };
    static const js::JsRegex scp("^git@github\\.com:([^\\s?#]+)$", "i");
    if (const auto match = scp.exec(value); match && match->groups[1] && matches(*match->groups[1])) return value;
    const std::string refused = "Registered origin is not a GitHub URL for '" + repository + "'.";
    const auto parsed = lapilli::url::parse(value);
    if (!parsed) throw CliError(refused);
    std::string hostname = parsed->hostname;
    std::string port = parsed->port;
    std::string pathname = parsed->pathname;
    std::string username = parsed->username;
    std::string password = parsed->password;
    std::string search = parsed->search;
    std::string hash = parsed->hash;
    if (!parsed->special) {
        // new URL keeps the authority of a non-special URL (ssh://git@github.com/owner/name.git).
        const std::string& opaque = parsed->opaque;
        const auto location = non_special_location(opaque);
        if (!location) throw CliError(refused);
        const std::string& host = location->first;
        const auto colon = host.rfind(':');
        const bool bracketed = !host.empty() && host.back() == ']';
        hostname = colon == std::string::npos || bracketed ? host : host.substr(0, colon);
        port = colon == std::string::npos || bracketed ? "" : host.substr(colon + 1);
        pathname = location->second;
        username.clear();
        password.clear();
        if (opaque.rfind("//", 0) == 0) {
            const std::string rest = opaque.substr(2);
            const std::string authority = rest.substr(0, rest.find_first_of("/?#"));
            if (const auto at = authority.rfind('@'); at != std::string::npos) {
                const std::string userinfo = authority.substr(0, at);
                const auto split = userinfo.find(':');
                username = userinfo.substr(0, split);
                if (split != std::string::npos) password = userinfo.substr(split + 1);
            }
        }
        search.clear();
        hash.clear();
        const auto query = opaque.find('?');
        const auto fragment = opaque.find('#');
        if (query != std::string::npos && (fragment == std::string::npos || query < fragment)) {
            const std::size_t query_end = fragment == std::string::npos ? opaque.size() : fragment;
            if (query_end > query + 1) search = opaque.substr(query, query_end - query);
        }
        if (fragment != std::string::npos && fragment + 1 < opaque.size()) hash = opaque.substr(fragment);
    }
    const bool is_github = js::to_lower_case(hostname) == "github.com";
    const bool is_https = parsed->protocol == "https:" && username.empty() && password.empty();
    const bool is_ssh = parsed->protocol == "ssh:" && username == "git" && password.empty();
    if (!is_github || (!is_https && !is_ssh) || !port.empty() || !search.empty() || !hash.empty() || !matches(pathname)) {
        throw CliError(refused);
    }
    return value;
}

} // namespace revisor::cli
