// Domain: remote-publication
#include "cli/push_guard.hpp"

#include "cli/api_client.hpp"
#include "cli/git.hpp"
#include "cli/local_pr_commands.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "lapilli/url.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/host_identifiers.hpp"
#include "logic/leakage.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <set>

namespace revisor::cli {
namespace {

const js::JsRegex& zero_sha() {
    static const js::JsRegex pattern("^0+$");
    return pattern;
}

bool starts_with(std::string_view text, std::string_view prefix) { return text.substr(0, prefix.size()) == prefix; }

/** text.split(/\r?\n/). */
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (true) {
        const auto end = text.find('\n', start);
        std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (end != std::string::npos && !line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return lines;
}

std::string hex_upper(unsigned char byte) {
    static const char* const kDigits = "0123456789ABCDEF";
    return std::string{'%', kDigits[byte >> 4], kDigits[byte & 15]};
}

/** The WHATWG path percent-encode set, for the path of a non-special URL. */
std::string encode_path(std::string_view path) {
    std::string out;
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte >= 0x7F || c == ' ' || c == '"' || c == '#' || c == '<' || c == '>' || c == '?' || c == '`'
            || c == '{' || c == '}') {
            out += hex_upper(byte);
        } else {
            out += c;
        }
    }
    return out;
}

bool is_dot(std::string_view segment) {
    std::string lower = js::to_lower_case(segment);
    return lower == "." || lower == "%2e";
}
bool is_double_dot(std::string_view segment) {
    std::string lower = js::to_lower_case(segment);
    return lower == ".." || lower == ".%2e" || lower == "%2e." || lower == "%2e%2e";
}

/** The path of a URL whose authority is given: dot segments resolved as the URL parser does. */
std::string normalize_url_path(std::string_view raw) {
    if (raw.empty()) return "";
    std::vector<std::string> segments;
    std::size_t start = 1;  // raw starts with '/'
    while (true) {
        const auto end = raw.find('/', start);
        const std::string segment(raw.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        const bool last = end == std::string_view::npos;
        if (is_double_dot(segment)) {
            if (!segments.empty()) segments.pop_back();
            if (last) segments.emplace_back();
        } else if (is_dot(segment)) {
            if (last) segments.emplace_back();
        } else {
            segments.push_back(segment);
        }
        if (last) break;
        start = end + 1;
    }
    std::string out;
    for (const std::string& segment : segments) out += "/" + segment;
    return encode_path(out);
}

/** `url.host` and `url.pathname` of new URL(text) for a non-special scheme with an authority (ssh://user@host/path). */
std::optional<std::pair<std::string, std::string>> non_special_host_path(std::string_view opaque) {
    if (!starts_with(opaque, "//")) return std::pair<std::string, std::string>{"", ""};
    std::string_view rest = opaque.substr(2);
    const auto authority_end = rest.find_first_of("/?#");
    std::string_view authority = rest.substr(0, authority_end);
    std::string_view after = authority_end == std::string_view::npos ? std::string_view() : rest.substr(authority_end);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos) authority = authority.substr(at + 1);
    std::string host;
    std::string port;
    if (starts_with(authority, "[")) {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        const auto parsed = lapilli::url::parse("http://" + std::string(authority.substr(0, close + 1)) + "/");
        if (!parsed) return std::nullopt;
        host = parsed->hostname;
        const std::string_view tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail[0] != ':') return std::nullopt;
            port = std::string(tail.substr(1));
        }
    } else {
        const auto colon = authority.find(':');
        host = std::string(authority.substr(0, colon));
        if (colon != std::string_view::npos) port = std::string(authority.substr(colon + 1));
        // The forbidden host code points of an opaque host.
        static const std::string kForbidden = std::string("\0\t\n\r #/<>?@[\\]^|", 17);
        if (host.find_first_of(kForbidden) != std::string::npos) return std::nullopt;
        std::string encoded;
        for (const char c : host) {
            const auto byte = static_cast<unsigned char>(c);
            encoded += (byte < 0x20 || byte >= 0x7F) ? hex_upper(byte) : std::string(1, c);
        }
        host = encoded;
    }
    if (!port.empty()) {
        if (!std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
        const auto first = port.find_first_not_of('0');
        port = first == std::string::npos ? "0" : port.substr(first);
        if (js::parse_integer<unsigned long>(port).value_or(65536) > 65535) return std::nullopt;
    }
    if (host.empty() && !port.empty()) return std::nullopt;
    const auto path_end = after.find_first_of("?#");
    const std::string path = normalize_url_path(after.substr(0, path_end));
    return std::pair<std::string, std::string>{port.empty() ? host : host + ":" + port, path};
}

/** location.toLowerCase().replace(/\/+$/, "").replace(/\.git$/, ""). */
std::string finish_location(const std::string& location) {
    std::string lower = js::to_lower_case(location);
    while (!lower.empty() && lower.back() == '/') lower.pop_back();
    if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".git") == 0) lower.erase(lower.size() - 4);
    return lower;
}

std::set<std::string> remote_urls(const std::string& repo_path, const std::string& name) {
    std::set<std::string> urls;
    for (const Args& args : {Args{"remote", "get-url", "--all", name}, Args{"remote", "get-url", "--push", "--all", name}}) {
        try {
            for (const std::string& line : split_lines(git(repo_path, args))) {
                if (auto normalized = normalize_remote_url(line)) urls.insert(*normalized);
            }
        } catch (const std::exception&) {
            // A remote without a readable URL simply cannot match a URL destination.
        }
    }
    return urls;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

struct PushRecord {
    std::string local_ref;
    std::string local_sha;
    std::string remote_ref;
    std::string remote_sha;
};

/** parsePushLines. */
std::vector<PushRecord> parse_push_lines(const std::string& input) {
    std::vector<PushRecord> records;
    for (const std::string& line : split_lines(input)) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        std::string current;
        bool in_space = false;
        for (const char32_t cp : js::code_points(js::trim(line))) {
            if (js::is_js_space(cp)) {
                if (!in_space) fields.push_back(current);
                current.clear();
                in_space = true;
                continue;
            }
            in_space = false;
            append_utf8(current, cp);
        }
        fields.push_back(current);
        const auto field = [&](std::size_t i) { return i < fields.size() ? fields[i] : std::string(); };
        PushRecord record{field(0), field(1), field(2), field(3)};
        if (record.local_ref.empty() || record.local_sha.empty() || record.remote_ref.empty() || record.remote_sha.empty()) continue;
        records.push_back(std::move(record));
    }
    return records;
}

Json env_object(const Env& env) {
    Json out = Json::object();
    for (const auto& [key, value] : env.list()) out[key] = value;
    return out;
}

/** scanCommitMessageLog. */
Json scan_commit_message_log(const std::string& stdout_text, const std::optional<logic::ConfidentialPolicy>& policy,
                             const Json& repository) {
    static const js::JsRegex full_sha("^(?:[0-9a-f]{40}|[0-9a-f]{64})$", "i");
    Json findings = Json::array();
    std::vector<logic::ConfidentialTerm> terms;
    std::vector<logic::HostDetector> detectors;
    if (policy) {
        for (const logic::ConfidentialTerm& term : policy->terms) {
            if (term.category && !term.category->empty()) {
                const Json* mode = js::get(&policy->categories, *term.category);
                if (js::equals(mode, "off")) continue;
            }
            terms.push_back(term);
        }
        for (const std::string& kind : logic::enabled_builtin_detector_kinds(policy->categories)) detectors.push_back({kind, kind});
    }
    const std::optional<std::vector<std::string>> exclusions =
        policy ? policy->workspace_roots : std::vector<std::string>{};
    std::size_t start = 0;
    while (start <= stdout_text.size()) {
        const auto end = stdout_text.find('\0', start);
        const std::string record = stdout_text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? stdout_text.size() + 1 : end + 1;
        if (js::trim(record).empty()) continue;
        const auto newline = record.find('\n');
        const std::string sha = js::trim(newline == std::string::npos ? record : record.substr(0, newline));
        if (!full_sha.test(sha)) throw CliError("Invalid outgoing commit message record.");
        const std::string message = newline == std::string::npos ? "" : record.substr(newline + 1);
        const std::string label = "commit/" + sha + "/message";
        const Json leaks = logic::scan_text_for_leaks(message, label);
        for (const Json& finding : leaks.at("findings")) findings.push_back(finding);
        const Json confidential = logic::scan_text_for_confidential_terms(Json(message), terms, label, detectors, exclusions);
        for (const Json& finding : confidential) {
            const Json* kind = js::get(&finding, "kind");
            const std::optional<std::string> kind_text =
                kind != nullptr && kind->is_string() ? std::optional<std::string>(kind->get<std::string>()) : std::nullopt;
            if (!logic::is_confidential_kind_enforced(policy ? &*policy : nullptr, repository, kind_text)) continue;
            Json entry = Json::object();
            entry["rule"] = "confidential-term";
            for (const auto& [key, value] : finding.items()) entry[key] = value;
            findings.push_back(std::move(entry));
        }
    }
    return findings;
}

struct OutgoingScan {
    double scanned_added_lines = 0;
    Json findings = Json::array();
};

OutgoingScan scan_outgoing_history(const std::string& repo_path, const PushRecord& record, const Json& repository,
                                   const Env& env, const std::vector<std::string>& remotes) {
    const Json local(record.local_sha);
    const Json remote(record.remote_sha);
    assert_safe_sha(&local, "Push source");
    assert_safe_sha(&remote, "Push destination");
    const std::optional<logic::ConfidentialPolicy> policy =
        logic::load_confidential_policy(logic::confidential_terms_path(env_object(env)));
    const Args range = outgoing_range_args(record.local_sha, record.remote_sha, remotes);
    Args patch_args{"log", "--format=", "--patch", "--no-ext-diff"};
    patch_args.insert(patch_args.end(), range.begin(), range.end());
    patch_args.emplace_back("--");
    Args message_args{"log", "-z", "--format=%H%n%B"};
    message_args.insert(message_args.end(), range.begin(), range.end());
    message_args.emplace_back("--");
    const std::string patches = git(repo_path, patch_args);
    const std::string messages = git(repo_path, message_args);
    const Json result = logic::scan_added_diff_for_leaks(patches);
    const Json message_findings = scan_commit_message_log(messages, policy, repository);
    OutgoingScan scan;
    scan.scanned_added_lines = result.at("scannedAddedLines").get<double>();
    scan.findings = result.at("findings");
    for (const Json& finding : message_findings) scan.findings.push_back(finding);
    return scan;
}

std::string normalize_root(const std::string& path) {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    while (!out.empty() && out.back() == '/') out.pop_back();
    return js::to_lower_case(out);
}

void update_push_guard(ApiClient& api, const Json* repository_name, Json push_guard) {
    Json body = Json::object();
    body["pushGuard"] = std::move(push_guard);
    api.post("/v1/repositories/" + lapilli::url::encode_uri_component(js::to_string(repository_name)) + "/push-guard", body);
}

} // namespace

std::optional<std::pair<std::string, std::string>> non_special_location(std::string_view opaque) {
    return non_special_host_path(opaque);
}

std::string now_iso() {
    const auto now = std::chrono::system_clock::now();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(millis / 1000);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(millis % 1000));
    return buffer;
}

std::optional<std::string> normalize_remote_url(std::string_view value) {
    const std::string text = js::trim(std::string(value));
    if (text.empty()) return std::nullopt;
    static const js::JsRegex scp(R"(^(?:[^@/\s]+@)?([^:/\s]+):(?!\/)(.+)$)");
    static const js::JsRegex scheme(R"(^[A-Za-z][A-Za-z0-9+.-]*:\/\/)");
    const auto match = scp.exec(text);
    std::string location;
    if (match && !scheme.test(text)) {
        location = *match->groups[1] + "/" + *match->groups[2];
    } else {
        const auto url = lapilli::url::parse(text);
        if (!url) return std::nullopt;
        if (url->special) {
            if (url->host().empty()) return std::nullopt;
            location = url->host() + url->pathname;
        } else {
            const auto parts = non_special_host_path(url->opaque);
            if (!parts || parts->first.empty()) return std::nullopt;
            location = parts->first + parts->second;
        }
    }
    return finish_location(location);
}

std::vector<std::string> guard_push_destinations(const Args& args) {
    std::vector<std::string> positionals;
    for (std::size_t index = 1; index < args.size(); ++index) {
        if (args[index] == "--repo" || args[index] == "--state") {
            ++index;
            continue;
        }
        if (!starts_with(args[index], "--")) positionals.push_back(args[index]);
    }
    if (positionals.size() > 2) positionals.resize(2);
    return positionals;
}

std::vector<std::string> resolve_destination_remotes(const std::string& repo_path, const std::vector<std::string>& destinations) {
    std::vector<std::string> wanted;
    for (const std::string& value : destinations) {
        std::string trimmed = js::trim(value);
        if (!trimmed.empty()) wanted.push_back(std::move(trimmed));
    }
    if (wanted.empty()) return {};
    static const js::JsRegex safe_remote("^[A-Za-z0-9_][A-Za-z0-9._/-]*$");
    std::vector<std::string> names;
    try {
        for (const std::string& line : split_lines(git(repo_path, {"remote"}))) {
            std::string name = js::trim(line);
            if (safe_remote.test(name)) names.push_back(std::move(name));
        }
    } catch (const std::exception&) {
        return {};
    }
    std::set<std::string> wanted_urls;
    for (const std::string& value : wanted) {
        if (auto normalized = normalize_remote_url(value)) wanted_urls.insert(*normalized);
    }
    std::vector<std::string> matches;
    for (const std::string& name : names) {
        if (std::find(wanted.begin(), wanted.end(), name) != wanted.end()) {
            matches.push_back(name);
            continue;
        }
        if (wanted_urls.empty()) continue;
        const std::set<std::string> urls = remote_urls(repo_path, name);
        if (std::any_of(urls.begin(), urls.end(), [&](const std::string& url) { return wanted_urls.count(url) > 0; })) {
            matches.push_back(name);
        }
    }
    return matches;
}

Args outgoing_range_args(const std::string& local_sha, const std::string& remote_sha, const std::vector<std::string>& remotes) {
    if (!zero_sha().test(remote_sha)) return {remote_sha + ".." + local_sha};
    if (remotes.empty()) return {local_sha};
    Args out{local_sha, "--not"};
    for (const std::string& name : remotes) out.push_back("--remotes=" + name);
    return out;
}

Json guard_main_push(const std::string& repo_path, const std::string& input, const Env& env,
                     const std::vector<std::string>& destinations) {
    ApiClient api(env);
    // ApiRepositoryRegistry.findRepositoryByPath: the registry over the loopback API.
    const Json body = api.get("/v1/repositories");
    const Json* listed = js::get(&body, "repositories");
    std::optional<Json> repository;
    const std::string wanted = normalize_root(repo_path);
    if (listed != nullptr && listed->is_array()) {
        for (const Json& candidate : *listed) {
            const Json* root = js::get(&candidate, "rootPath");
            if (root != nullptr && root->is_string() && normalize_root(root->get<std::string>()) == wanted) {
                repository = candidate;
                break;
            }
        }
    }
    if (!repository) throw CliError("Repository is not registered in Revisor: " + repo_path);
    const Json* name = js::get(&*repository, "repository");
    const Json name_value = name == nullptr ? Json() : *name;
    const bool github_workflow = resolve_repository_workflow(&*repository, env) == "github";
    const bool authorized_publication = env.get("REVISOR_PUBLISHING") == std::optional<std::string>("1");
    const bool authorized_branch_publication = env.get("REVISOR_BRANCH_PUBLISHING") == std::optional<std::string>("1");
    const bool allows_branch_push = github_workflow || authorized_branch_publication;
    const std::vector<PushRecord> pushes = parse_push_lines(input);
    const std::string base_branch = "refs/heads/" + js::to_string(js::get(&*repository, "baseRef"));

    Json blocked_refs = Json::array();
    if (!allows_branch_push) {
        for (const PushRecord& record : pushes) {
            if (starts_with(record.remote_ref, "refs/heads/") && record.remote_ref != base_branch && !zero_sha().test(record.local_sha)) {
                blocked_refs.push_back(record.remote_ref);
            }
        }
    }
    const std::string checked_at = now_iso();
    const auto outcome = [&](bool allowed, bool amend_required) {
        Json out = Json::object();
        out["allowed"] = allowed;
        out["amendRequired"] = amend_required;
        return out;
    };
    if (!blocked_refs.empty()) {
        Json guard = Json::object();
        guard["status"] = "branch_push_blocked";
        guard["checkedAt"] = checked_at;
        guard["blockedRefs"] = blocked_refs;
        guard["scannedAddedLines"] = 0;
        guard["findings"] = Json::array();
        update_push_guard(api, name, guard);
        Json out = outcome(false, false);
        if (name != nullptr) out["repository"] = *name;
        out["blockedRefs"] = blocked_refs;
        out["findings"] = Json::array();
        out["scannedAddedLines"] = 0;
        return out;
    }
    bool main_or_tag = false;
    for (const PushRecord& record : pushes) {
        if ((record.remote_ref == base_branch && !zero_sha().test(record.local_sha)) || starts_with(record.remote_ref, "refs/tags/")) {
            main_or_tag = true;
        }
    }
    if (main_or_tag && !github_workflow && !authorized_publication) {
        Json guard = Json::object();
        guard["status"] = "revisor_publication_required";
        guard["checkedAt"] = checked_at;
        guard["scannedAddedLines"] = 0;
        guard["findings"] = Json::array();
        update_push_guard(api, name, guard);
        Json out = outcome(false, false);
        out["publicationRequired"] = true;
        if (name != nullptr) out["repository"] = *name;
        out["findings"] = Json::array();
        out["scannedAddedLines"] = 0;
        return out;
    }
    double scanned = 0;
    Json findings = Json::array();
    std::vector<const PushRecord*> scanned_pushes;
    for (const PushRecord& record : pushes) {
        if (!zero_sha().test(record.local_sha)) scanned_pushes.push_back(&record);
    }
    const std::vector<std::string> remotes =
        scanned_pushes.empty() ? std::vector<std::string>{} : resolve_destination_remotes(repo_path, destinations);
    for (const PushRecord* record : scanned_pushes) {
        OutgoingScan scan = scan_outgoing_history(repo_path, *record, name_value, env, remotes);
        scanned += scan.scanned_added_lines;
        for (Json& finding : scan.findings) findings.push_back(std::move(finding));
    }
    Json guard = Json::object();
    guard["status"] = findings.empty() ? "safe" : "amend_required";
    guard["checkedAt"] = checked_at;
    guard["scannedAddedLines"] = js::number(scanned);
    guard["findings"] = findings;
    update_push_guard(api, name, guard);
    Json out = outcome(findings.empty(), !findings.empty());
    if (name != nullptr) out["repository"] = *name;
    out["findings"] = findings;
    out["scannedAddedLines"] = js::number(scanned);
    return out;
}

int run_guard_push(const Args& args, const Env& env, const Io& io) {
    const auto repo_path = option(args, "--repo");
    if (!repo_path || repo_path->empty()) throw CliError("guard-push requires --repo.");
    const std::vector<std::string> destinations = guard_push_destinations(args);
    const Json result = guard_main_push(*repo_path, io.read_stdin(), env, destinations);
    if (!result.at("allowed").get<bool>()) {
        if (js::truthy(js::get(&result, "publicationRequired"))) {
            io.err << "Revisor blocked a direct main push. Merge and publish the reviewed local PR through Revisor.\n"
                      "For an explicitly approved history replacement, use revisor push --handoff <json-file> --session-id <Cc session>.\n";
            return 1;
        }
        const Json* blocked = js::get(&result, "blockedRefs");
        if (blocked != nullptr && blocked->is_array() && !blocked->empty()) {
            io.err << "Revisor blocked non-main branch push: " << js::join(*blocked, ", ") << ". Feature branches must remain local.\n";
            return 1;
        }
        const Json& findings = result.at("findings");
        io.err << "Revisor blocked main push: " << findings.size()
               << " potential leakage finding(s). Amend the local commit and push again; no branch data was sent to GitHub.\n";
        for (const Json& finding : findings) {
            io.err << "- " << js::to_string(js::get(&finding, "rule")) << ": " << js::to_string(js::get(&finding, "path")) << ":"
                   << js::to_string(js::get(&finding, "line")) << "\n";
        }
        return 1;
    }
    io.err << "Revisor push guard passed (" << js::to_string(&result.at("scannedAddedLines")) << " added line(s) scanned).\n";
    return 0;
}

} // namespace revisor::cli
