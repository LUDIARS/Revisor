#include "cli/simple_commands.hpp"

#include "cli/api_client.hpp"
#include "cli/catalog.hpp"
#include "cli/git.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/http/client.hpp"
#include "lapilli/json.hpp"
#include "lapilli/url.hpp"

#include <cstdlib>
#include <fstream>

namespace revisor::cli {
namespace {

const std::string kLocalVersionFile = ".revisor-version";
const std::string kUninitialized = "uninitialized";

/** required(value, message) of src/release-local-command.mjs. */
std::string required(const std::optional<std::string>& value, const std::string& message) {
    if (!value || js::trim(*value).empty()) throw CliError(message);
    return *value;
}

std::string stringify_or_undefined(const Json* value) {
    return value == nullptr ? std::string("undefined") : lapilli::json::stringify(*value, 2);
}

bool safe_integer_digits(const std::string& digits) {
    // Number(digits) for a canonical decimal: safe while it is at most 2^53 - 1.
    if (digits.size() < 16) return true;
    return std::strtod(digits.c_str(), nullptr) <= 9007199254740991.0;
}

} // namespace

/** normalizeLocalVersion. */
std::string normalize_local_version(const std::string& value, bool allow_uninitialized) {
    const std::string version = js::trim(value);
    if (allow_uninitialized && version == kUninitialized) return version;
    static const js::JsRegex pattern(R"(^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$)");
    const auto match = pattern.exec(version);
    bool safe = match.has_value();
    if (match) {
        for (std::size_t i = 1; i <= 3; ++i) safe = safe && safe_integer_digits(*match->groups[i]);
    }
    if (!safe) throw CliError(kLocalVersionFile + " must contain one canonical MAJOR.MINOR.PATCH version.");
    return version;
}

namespace {

std::string version_path(const std::string& root_path) { return node_path::join({root_path, kLocalVersionFile}); }

void assert_tracked(const std::string& root_path) {
    if (git(root_path, {"ls-files", "--", kLocalVersionFile}) == kLocalVersionFile) return;
    throw CliError(kLocalVersionFile + " must be committed on the base branch before publishing.");
}

/** prepareLocalVersionFile. */
std::string prepare_local_version_file(const std::string& root_path) {
    assert_tracked(root_path);
    const std::string version = normalize_local_version(read_text_file(version_path(root_path)), true);
    git(root_path, {"update-index", "--skip-worktree", "--", kLocalVersionFile});
    return version;
}

} // namespace

std::string read_local_version(const std::string& root_path, bool allow_uninitialized) {
    assert_tracked(root_path);
    const std::string flag = git(root_path, {"ls-files", "-t", "--", kLocalVersionFile});
    if (flag.rfind("S ", 0) != 0) {
        throw CliError(kLocalVersionFile + " is not managed with skip-worktree; register the repository again.");
    }
    return normalize_local_version(read_text_file(version_path(root_path)), allow_uninitialized);
}

std::string write_local_version(const std::string& root_path, const std::string& tag) {
    const std::string version = normalize_local_version(tag.rfind('v', 0) == 0 ? tag.substr(1) : tag, false);
    prepare_local_version_file(root_path);
    std::ofstream file(lapilli::fs::from_utf8(version_path(root_path)), std::ios::binary | std::ios::trunc);
    file << version << "\n";
    if (!file.good()) throw CliError("Cannot write " + version_path(root_path));
    return version;
}

std::optional<int> run_release_command(const Args& args, const Env& env, const Io& io) {
    if (args.empty() || args[0] != "release") return std::nullopt;
    const std::string repository = required(args.size() > 1 ? std::optional<std::string>(args[1]) : std::nullopt,
                                            "release requires <owner/name>.");
    // requestBody(args): validated and read before the token and the port.
    const auto kind = option(args, "--kind");
    if (kind != std::optional<std::string>("major") && kind != std::optional<std::string>("minor")) {
        throw CliError("release requires --kind major|minor.");
    }
    const std::string notes_file = required(option(args, "--notes-file"), "release requires --notes-file.");
    Json body = Json::object();
    body["kind"] = *kind;
    body["expectedVersion"] = required(option(args, "--expected-version"), "release requires --expected-version.");
    body["title"] = required(option(args, "--title"), "release requires --title.");
    body["notes"] = read_text_file(notes_file);
    body["confirmed"] = true;
    if (has(args, "--no-github-release")) body["githubRelease"] = false;
    if (has(args, "--github-release")) body["githubRelease"] = true;
    const std::string payload = lapilli::json::stringify(body);
    const std::string authorization = workflow_authorization(env);
    const int port = catalog::resolve_service_port(node_path::cwd(), "revisor");

    lapilli::http::ClientRequest request;
    request.method = "POST";
    request.url = "http://127.0.0.1:" + std::to_string(port) + "/v1/repositories/"
                  + lapilli::url::encode_uri_component(repository) + "/releases";
    request.headers.emplace_back("accept", "*/*");
    request.headers.emplace_back("content-type", "application/json");
    request.headers.emplace_back("authorization", authorization);
    request.body = payload;
    request.redirect = lapilli::http::RedirectMode::follow;
    lapilli::http::FetchFailure failure;
    const auto response = lapilli::http::try_fetch(request, &failure);
    if (!response) js::throw_type_error("fetch failed");

    // response.json().catch(() => ({}))
    Json answer = Json::object();
    try {
        answer = parse_js_json(js::decode_utf8_lossy(response->body));
    } catch (const std::exception&) {
        answer = Json::object();
    }
    if (response->status < 200 || response->status > 299) {
        const Json* error = js::get_strict(&answer, "error", "body.error");
        throw CliError(js::nullish(error) ? "Release API returned HTTP " + std::to_string(response->status) + "."
                                          : js::to_string(error));
    }
    const Json* release = js::get_strict(&answer, "release", "body.release");
    if (has(args, "--json")) {
        io.out << stringify_or_undefined(release) << "\n";
    } else if (const Json* github = js::get_strict(release, "githubRelease", "body.release.githubRelease");
               github != nullptr && github->is_boolean() && !github->get<bool>()) {
        const std::string tag = js::to_string(js::get(release, "tag"));
        io.out << "Published " << tag << " for " << js::to_string(js::get(release, "repository")) << " (tag only, no GitHub Release).\n";
    } else {
        const std::string tag = js::to_string(js::get_strict(release, "tag", "body.release.tag"));
        io.out << "Published " << tag << " for " << js::to_string(js::get(release, "repository")) << ".\n";
    }
    return 0;
}

std::optional<int> run_repository_notify_command(const Args& args, const Env& env, const Io& io) {
    if (args.size() < 2 || args[0] != "repo" || args[1] != "notify") return std::nullopt;
    const std::string repository = args.size() > 2 ? args[2] : "";
    const auto release = option(args, "--release");
    if (repository.empty() || !release || release->empty()) {
        throw CliError("repo notify requires <owner/name> and --release <json-array>.");
    }
    Json notify = Json::object();
    notify["release"] = parse_js_json(*release);
    const auto merged = option(args, "--merged");
    if (merged && !merged->empty()) notify["merged"] = parse_js_json(*merged);
    Json payload = Json::object();
    payload["notify"] = notify;
    ApiClient api(env);
    const Json body = api.patch("/v1/repositories/" + lapilli::url::encode_uri_component(repository) + "/notify", payload);
    const Json* updated = js::get_strict(&body, "repository", "body.repository");
    if (has(args, "--json")) {
        io.out << stringify_or_undefined(updated) << "\n";
    } else {
        const std::string name = js::to_string(js::get_strict(updated, "repository", "body.repository.repository"));
        io.out << "Updated notifications for " << name << ".\n";
    }
    return 0;
}

} // namespace revisor::cli
