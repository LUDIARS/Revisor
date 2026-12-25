// Domain: service-version
#include "cli/service_versions.hpp"

#include "cli/api_client.hpp"
#include "cli/catalog.hpp"
#include "cli/git.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "common/numbers.hpp"
#include "lapilli/http/client.hpp"
#include "lapilli/json.hpp"
#include "lapilli/url.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <set>

namespace revisor::cli {
namespace {

constexpr std::chrono::milliseconds kProbeTimeout{3000};
constexpr std::size_t kMaxVersionLength = 64;
constexpr std::size_t kMaxParallelProbes = 8;

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    if (from.empty()) return text;
    std::size_t at = 0;
    while ((at = text.find(from, at)) != std::string::npos) {
        text.replace(at, from.size(), to);
        at += to.size();
    }
    return text;
}

/** scalar(block, key, { indent }). */
std::optional<std::string> scalar(const std::string& block, const std::string& key, int indent = 4) {
    const js::JsRegex pattern("^ {" + std::to_string(indent) + "}" + key + ":[ \\t]*(.+?)[ \\t]*$", "m");
    const auto match = pattern.exec(block);
    if (!match || !match->groups[1]) return std::nullopt;
    std::string value = *match->groups[1];
    // value.replace(/^["']|["']$/g, ""): a leading and a trailing quote (a lone quote is both).
    if (!value.empty() && (value.front() == '"' || value.front() == '\'')) value.erase(0, 1);
    if (!value.empty() && (value.back() == '"' || value.back() == '\'')) value.pop_back();
    const std::string unquoted = js::trim(value);
    if (unquoted.empty()) return std::nullopt;
    return unquoted;
}

std::optional<int> port_of(const std::string& block) {
    const auto raw = scalar(block, "port");
    const Json value = raw ? Json(*raw) : Json();
    const double number = js::to_number(&value);
    if (std::isfinite(number) && std::floor(number) == number && number >= 1 && number <= 65535) return static_cast<int>(number);
    return std::nullopt;
}

/** loopbackHost(url). */
std::string loopback_host(const std::string& url) {
    auto parsed = lapilli::url::parse(url);
    if (!parsed) return url;
    if (parsed->special && parsed->hostname == "localhost") parsed->hostname = "127.0.0.1";
    return parsed->href();
}

std::optional<std::string> health_url(const std::string& block) {
    static const js::JsRegex pattern(R"(^ {4}health:\n((?: {6}.*\n?)*))", "m");
    const auto match = pattern.exec(block);
    if (!match || !match->groups[1] || match->groups[1]->empty()) return std::nullopt;
    const auto url = scalar(*match->groups[1], "url", 6);
    if (!url) return std::nullopt;
    return loopback_host(*url);
}

std::optional<std::string> lower(const std::optional<std::string>& value) {
    if (!value || value->empty()) return std::nullopt;
    return js::to_lower_case(*value);
}

/** path.basename on the platform's separators. */
std::string basename_of(const std::string& path) {
    const auto slash = path.find_last_of(node_process::is_windows() ? "/\\" : "/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<std::optional<std::string>> aliases(const ServiceDefinition& definition, int tier) {
    if (tier == 0) return {lower(definition.code)};
    if (tier == 1) return {lower(definition.project_code)};
    std::optional<std::string> repo_tail;
    if (definition.repo) {
        const auto slash = definition.repo->rfind('/');
        repo_tail = slash == std::string::npos ? *definition.repo : definition.repo->substr(slash + 1);
    }
    std::optional<std::string> cwd_base;
    if (definition.cwd) {
        std::string trimmed = *definition.cwd;
        while (!trimmed.empty() && (trimmed.back() == '/' || trimmed.back() == '\\')) trimmed.pop_back();
        cwd_base = basename_of(trimmed);
    }
    return {lower(definition.repo), lower(repo_tail), lower(cwd_base)};
}

// ---- versions -------------------------------------------------------------------------------------

Json opt_string(const std::optional<std::string>& value) { return value ? Json(*value) : Json(); }

bool has_unsafe_character(const std::string& value) {
    for (const char32_t cp : js::code_points(value)) {
        if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) || cp == 0x2028 || cp == 0x2029) return true;
    }
    return false;
}

Json sanitize_version(const Json* value) {
    if (value == nullptr || !value->is_string()) return Json();
    const std::string version = js::trim(value->get<std::string>());
    if (version.empty() || js::utf16_length(version) > kMaxVersionLength || has_unsafe_character(version)) return Json();
    return version;
}

struct Running {
    bool reachable = false;
    Json version;
    Json error;
};

Running probe_running_version(const ServiceDefinition& definition) {
    if (!definition.health_url) return {false, Json(), "No health endpoint is declared in the catalog."};
    const auto url = lapilli::url::parse(*definition.health_url);
    if (!url) return {false, Json(), "Failed to parse URL from " + *definition.health_url};
    lapilli::http::ClientRequest request;
    request.method = "GET";
    request.url = url->href();
    request.headers.emplace_back("accept", "application/json");
    request.redirect = lapilli::http::RedirectMode::follow;
    request.timeout = kProbeTimeout;
    request.connect_timeout = kProbeTimeout;
    lapilli::http::FetchFailure failure;
    const auto response = lapilli::http::try_fetch(request, &failure);
    if (!response) {
        if (failure.kind == lapilli::http::FetchErrorKind::timeout) {
            return {false, Json(), "The operation was aborted due to timeout"};
        }
        return {false, Json(), "fetch failed"};
    }
    if (response->status < 200 || response->status > 299) {
        return {false, Json(), "Health responded " + std::to_string(response->status) + "."};
    }
    try {
        const Json body = parse_js_json(js::decode_utf8_lossy(response->body));
        return {true, sanitize_version(js::get(&body, "version")), Json()};
    } catch (const std::exception& error) {
        return {false, Json(), error.what()};
    }
}

/** The probe of every definition, in order, a few at a time: one silent service must not add up. */
std::vector<Running> probe_running_versions(const std::vector<ServiceDefinition>& definitions) {
    std::vector<Running> out(definitions.size());
    std::atomic<std::size_t> next{0};
    const auto work = [&] {
        for (std::size_t at = next++; at < definitions.size(); at = next++) out[at] = probe_running_version(definitions[at]);
    };
    std::vector<std::future<void>> workers;
    for (std::size_t i = 0; i < std::min(kMaxParallelProbes, definitions.size()); ++i) {
        workers.push_back(std::async(std::launch::async, work));
    }
    for (auto& worker : workers) worker.get();
    return out;
}

Json read_package_version(const ServiceDefinition& definition) {
    if (!definition.cwd || definition.cwd->empty()) return Json();
    try {
        const Json manifest = parse_js_json(read_text_file(node_path::join({*definition.cwd, "package.json"})));
        return sanitize_version(js::get(&manifest, "version"));
    } catch (const std::exception&) {
        return Json();
    }
}

/** normalizePath(value). */
std::string normalize_path(const Json* value) {
    std::string out = js::nullish(value) ? std::string() : js::to_string(value);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (!out.empty() && out.back() == '/') out.pop_back();
    return js::to_lower_case(out);
}

/** A release projection; nullopt fields are `undefined` (absent from JSON). */
struct Release {
    Json repository;
    std::optional<Json> version = Json();
    Json status;
    Json latest_release_tag;
    Json unreleased_commits;
};

const Json* match_repository(const ServiceDefinition& definition, const Json& repositories) {
    const Json cwd_value = opt_string(definition.cwd);
    const std::string cwd = normalize_path(&cwd_value);
    if (cwd.empty()) return nullptr;
    if (!repositories.is_null() && !repositories.is_array()) js::throw_type_error("(repositories ?? []).filter is not a function");
    std::vector<const Json*> matches;
    if (repositories.is_array()) {
        for (const Json& repository : repositories) {
            const std::string root = normalize_path(js::get_strict(&repository, "rootPath", "repository.rootPath"));
            if (!root.empty() && (cwd == root || cwd.rfind(root + "/", 0) == 0)) matches.push_back(&repository);
        }
    }
    std::stable_sort(matches.begin(), matches.end(), [](const Json* left, const Json* right) {
        return js::utf16_length(normalize_path(js::get(right, "rootPath"))) < js::utf16_length(normalize_path(js::get(left, "rootPath")));
    });
    return matches.empty() ? nullptr : matches.front();
}

bool is_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::floor(number) == number;
}

/** inspectLocalVersionState(rootPath): { status, version }. */
std::pair<std::string, Json> inspect_local_version_state(const Json* root_value) {
    static const std::string kFile = ".revisor-version";
    try {
        if (root_value == nullptr || !root_value->is_string()) js::throw_type_error("The \"options.cwd\" property must be of type string.");
        const std::string root = root_value->get<std::string>();
        if (git(root, {"ls-files", "--", kFile}) != kFile) return {"missing", Json()};
        const std::string text = js::trim(read_text_file(node_path::join({root, kFile})));
        static const js::JsRegex pattern(R"(^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$)");
        if (text != "uninitialized") {
            const auto match = pattern.exec(text);
            bool safe = match.has_value();
            for (std::size_t i = 1; safe && i <= 3; ++i) {
                const auto number = js::parse_integer<long long>(*match->groups[i]);
                safe = number && *number <= 9'007'199'254'740'991;
            }
            if (!safe) return {"invalid", Json()};
        }
        git(root, {"ls-files", "-t", "--", kFile});
        return {text == "uninitialized" ? "uninitialized" : "ready", text};
    } catch (const std::exception&) {
        return {"invalid", Json()};
    }
}

Release read_release(const ServiceDefinition& definition, const Json& repositories, const ReleaseStateReader& release_state) {
    Release release;
    const Json* match = match_repository(definition, repositories);
    if (match == nullptr) return release;
    const Json* name = js::get(match, "repository");
    release.repository = name == nullptr ? Json() : *name;
    if (release_state) {
        try {
            const Json state = release_state(js::to_string(name));
            if (js::truthy(&state)) {
                const Json* version = js::get(&state, "version");
                const Json* status = js::get(version, "status");
                if (js::equals(status, "ready")) {
                    const Json* value = js::get(version, "version");
                    release.version = value == nullptr ? std::nullopt : std::optional<Json>(*value);
                } else {
                    release.version = Json();
                }
                release.status = js::nullish(status) ? Json() : *status;
                const Json* tag = js::get(&state, "latestReleaseTag");
                release.latest_release_tag = js::nullish(tag) ? Json() : *tag;
                const Json* count = js::get(&state, "unreleasedCommitCount");
                release.unreleased_commits = is_integer(count) ? *count : Json();
                return release;
            }
        } catch (const std::exception&) {
            // One repository's release state failing still leaves the version file.
        }
    }
    const auto [status, version] = inspect_local_version_state(js::get(match, "rootPath"));
    release.version = status == "ready" ? version : Json();
    release.status = status;
    return release;
}

bool nullish_opt(const std::optional<Json>& value) { return !value || value->is_null(); }

Json describe_service(const ServiceDefinition& definition, const Running& running, const Json& repositories,
                      const ReleaseStateReader& release_state) {
    const Json package_version = read_package_version(definition);
    const Release release = read_release(definition, repositories, release_state);

    // released = release.version ?? withoutTagPrefix(release.latestReleaseTag)
    std::optional<Json> released = release.version;
    if (nullish_opt(released)) {
        released = release.latest_release_tag.is_string()
                       ? Json(release.latest_release_tag.get<std::string>().rfind('v', 0) == 0
                                  ? release.latest_release_tag.get<std::string>().substr(1)
                                  : release.latest_release_tag.get<std::string>())
                       : Json();
    }
    // withDistance(released, unreleasedCommits)
    std::optional<Json> distance = released;
    const Json* released_ptr = released ? &*released : nullptr;
    if (js::truthy(released_ptr) && is_integer(&release.unreleased_commits) && release.unreleased_commits.get<double>() > 0) {
        distance = Json(js::to_string(released_ptr) + "+" + js::to_string(&release.unreleased_commits));
    }
    Json representative = !nullish_opt(distance) ? *distance : !running.version.is_null() ? running.version : package_version;

    Json drift = Json::array();
    const auto strict_differs = [](const Json& left, const Json& right) { return left != right; };
    if (js::truthy(released_ptr) && js::truthy(&running.version) && strict_differs(running.version, *released)) {
        drift.push_back("running_differs_from_release");
    }
    if (js::truthy(released_ptr) && js::truthy(&package_version) && strict_differs(package_version, *released)) {
        drift.push_back("package_differs_from_release");
    }
    if (js::truthy(&running.version) && js::truthy(&package_version) && running.version != package_version) {
        drift.push_back("running_differs_from_package");
    }
    if (is_integer(&release.unreleased_commits) && release.unreleased_commits.get<double>() > 0) drift.push_back("unreleased_commits");

    Json out = Json::object();
    out["service"] = opt_string(definition.code);
    out["name"] = opt_string(definition.name);
    out["repository"] = release.repository;
    out["cwd"] = opt_string(definition.cwd);
    out["port"] = definition.port ? Json(*definition.port) : Json();
    out["version"] = representative;
    Json running_json = Json::object();
    running_json["reachable"] = running.reachable;
    running_json["version"] = running.version;
    running_json["error"] = running.error;
    out["running"] = running_json;
    out["packageVersion"] = package_version;
    if (release.version) out["releaseVersion"] = *release.version;
    out["releaseStatus"] = release.status;
    out["latestReleaseTag"] = release.latest_release_tag;
    out["unreleasedCommits"] = release.unreleased_commits;
    out["drift"] = drift;
    return out;
}

/** formatServiceVersionLine(service). */
std::string format_line(const Json& service) {
    const Json* running = js::get(&service, "running");
    const auto or_text = [](const Json* value, const std::string& fallback) {
        return js::nullish(value) ? fallback : js::to_string(value);
    };
    const std::string running_text = js::truthy(js::get(running, "reachable"))
                                         ? "running " + or_text(js::get(running, "version"), "(unreported)")
                                         : "not running";
    const Json* unreleased = js::get(&service, "unreleasedCommits");
    const std::string unreleased_text = is_integer(unreleased) && unreleased->get<double>() > 0
                                            ? ", " + js::to_string(unreleased) + " unreleased commit(s)"
                                            : "";
    return or_text(js::get(&service, "service"), "") + ": " + or_text(js::get(&service, "version"), "unknown") + " (" + running_text
           + ", package " + or_text(js::get(&service, "packageVersion"), "-") + ", tag "
           + or_text(js::get(&service, "latestReleaseTag"), "-") + ", version file "
           + or_text(js::get(&service, "releaseVersion"), "-") + unreleased_text + ")";
}

/** parseServiceSelectors(values). */
std::vector<std::string> parse_service_selectors(const std::vector<std::string>& values) {
    std::vector<std::string> selectors;
    for (const std::string& value : values) {
        std::size_t start = 0;
        while (true) {
            const auto comma = value.find(',', start);
            std::string part = js::trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (!part.empty() && std::find(selectors.begin(), selectors.end(), part) == selectors.end()) selectors.push_back(part);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    if (selectors.empty()) throw CliError("At least one service must be named.");
    return selectors;
}

} // namespace

std::vector<ServiceDefinition> parse_service_definitions(const std::string& catalog_text, const std::string& workspace_root) {
    // .replace(/\r\n?/g, "\n").split(/(?=^ {2}- code:)/m)
    std::string text;
    for (std::size_t i = 0; i < catalog_text.size(); ++i) {
        if (catalog_text[i] == '\r') {
            text += '\n';
            if (i + 1 < catalog_text.size() && catalog_text[i + 1] == '\n') ++i;
        } else {
            text += catalog_text[i];
        }
    }
    std::vector<std::string> blocks;
    std::size_t start = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const bool line_start = at == 0 || text[at - 1] == '\n';
        if (at > 0 && line_start && text.compare(at, 9, "  - code:") == 0) {
            blocks.push_back(text.substr(start, at - start));
            start = at;
        }
    }
    blocks.push_back(text.substr(start));
    std::vector<ServiceDefinition> definitions;
    for (const std::string& block : blocks) {
        if (block.rfind("  - code:", 0) != 0) continue;
        ServiceDefinition definition;
        definition.code = scalar(block, "- code", 2);
        if (!definition.code) continue;
        definition.name = scalar(block, "name");
        definition.port = port_of(block);
        if (auto cwd = scalar(block, "cwd")) {
            std::string root = workspace_root;
            std::replace(root.begin(), root.end(), '\\', '/');
            definition.cwd = replace_all(*cwd, "${ARS_ROOT}", root);
        }
        definition.repo = scalar(block, "repo");
        definition.project_code = scalar(block, "project_code");
        definition.health_url = health_url(block);
        definitions.push_back(std::move(definition));
    }
    return definitions;
}

std::vector<ServiceDefinition> list_service_definitions(const std::string& cwd) {
    const std::string root = catalog::find_workspace_root(cwd);
    std::vector<std::string> sources;
    if (auto central = catalog::central_catalog(cwd)) sources.push_back(*central);
    const auto names = catalog::directory_names(root);
    if (!names) throw CliError("ENOENT: no such file or directory, scandir '" + root + "'");
    for (const std::string& name : *names) {
        const std::string fragment = node_path::join({root, name, "excubitor.catalog.yaml"});
        if (exists(fragment)) sources.push_back(fragment);
    }
    std::vector<ServiceDefinition> out;
    std::set<std::string> seen;
    for (const std::string& source : sources) {
        std::vector<ServiceDefinition> definitions;
        try {
            definitions = parse_service_definitions(read_text_file(source), root);
        } catch (const std::exception&) {
            continue;
        }
        for (ServiceDefinition& definition : definitions) {
            if (seen.insert(*definition.code).second) out.push_back(std::move(definition));
        }
    }
    return out;
}

std::vector<ServiceDefinition> find_service_definitions(const std::vector<ServiceDefinition>& definitions, const std::string& identifier) {
    const auto needle = lower(js::trim(identifier));
    if (!needle) return {};
    for (int tier = 0; tier < 3; ++tier) {
        std::vector<ServiceDefinition> matches;
        for (const ServiceDefinition& definition : definitions) {
            const auto names = aliases(definition, tier);
            if (std::find(names.begin(), names.end(), needle) != names.end()) matches.push_back(definition);
        }
        if (!matches.empty()) return matches;
    }
    return {};
}

Json collect_service_versions(const std::vector<std::string>& selectors, const std::string& cwd, const Json& repositories,
                              const ReleaseStateReader& release_state) {
    const std::vector<ServiceDefinition> definitions = list_service_definitions(cwd);
    struct Named {
        std::string requested;
        std::size_t count = 0;
    };
    std::vector<Named> named;
    std::vector<ServiceDefinition> matched;
    for (const std::string& requested : parse_service_selectors(selectors)) {
        const auto matches = find_service_definitions(definitions, requested);
        named.push_back({requested, matches.size()});
        matched.insert(matched.end(), matches.begin(), matches.end());
    }
    const std::vector<Running> running = probe_running_versions(matched);
    Json results = Json::array();
    std::size_t at = 0;
    for (const Named& entry : named) {
        Json services = Json::array();
        for (std::size_t i = 0; i < entry.count; ++i, ++at) {
            services.push_back(describe_service(matched[at], running[at], repositories, release_state));
        }
        Json result = Json::object();
        result["requested"] = entry.requested;
        result["found"] = entry.count > 0;
        result["services"] = std::move(services);
        results.push_back(std::move(result));
    }
    return results;
}

std::optional<int> run_service_version_command(const Args& args, const Env& env, const Io& io) {
    if (args.size() < 2 || args[0] != "version" || args[1] != "services") return std::nullopt;
    ApiClient api(env);
    Json repositories = Json::array();
    bool reachable = true;
    try {
        const Json body = api.get("/v1/repositories");
        const Json* listed = js::get_strict(&body, "repositories", "(await api.get(...)).repositories");
        repositories = js::nullish(listed) ? Json::array() : *listed;
    } catch (const ServerUnavailableError&) {
        repositories = Json::array();
        reachable = false;
    }
    std::vector<std::string> selectors;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i].rfind("--", 0) != 0) selectors.push_back(args[i]);
    }
    const Json results = collect_service_versions(selectors, node_path::cwd(), repositories, [&api](const std::string& repository) {
        const Json body = api.get("/v1/repositories/" + lapilli::url::encode_uri_component(repository) + "/release-state");
        const Json* state = js::get_strict(&body, "releaseState", "body.releaseState");
        return js::nullish(state) ? Json() : *state;
    });
    const std::string note = "Revisor サーバに届かないため、公開済みの版 (release state) は空欄です。";
    if (has(args, "--json")) {
        Json out = Json::object();
        out["versions"] = results;
        if (!reachable) out["note"] = note;
        io.out << lapilli::json::stringify(out, 2) << "\n";
    } else {
        std::string text;
        bool first = true;
        for (const Json& result : results) {
            std::vector<std::string> lines;
            if (result.at("found").get<bool>()) {
                for (const Json& service : result.at("services")) lines.push_back(format_line(service));
            } else {
                lines.push_back(result.at("requested").get<std::string>() + ": not registered in Excubitor");
            }
            for (const std::string& line : lines) {
                text += (first ? "" : "\n") + line;
                first = false;
            }
        }
        io.out << text << (reachable ? "" : "\n(" + note + ")") << "\n";
    }
    return 0;
}

} // namespace revisor::cli
