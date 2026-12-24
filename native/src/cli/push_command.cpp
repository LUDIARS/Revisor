// Domain: remote-publication
#include "cli/push_command.hpp"

#include "cli/api_client.hpp"
#include "cli/catalog.hpp"
#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "cli/git.hpp"
#include "cli/github_access.hpp"
#include "cli/local_pr_commands.hpp"
#include "cli/service_log.hpp"
#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/http/client.hpp"
#include "lapilli/url.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

namespace revisor::cli {
namespace {

constexpr const char* kBranchPushFlag = "REVISOR_BRANCH_PUBLISHING";
constexpr const char* kApprovedReason = "WARNING approved for this push only; existing Git hooks still apply";

// ---- the registry over the loopback API (src/revisor-api-repositories.mjs) ------------------------

std::string normalize_root(const std::string& path) {
    std::string out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    while (!out.empty() && out.back() == '/') out.pop_back();
    return js::to_lower_case(out);
}

/** ApiRepositoryRegistry#findRepositoryByPath: one GET per lookup, as Node does. */
std::optional<Json> find_repository_by_path(ApiClient& api, const std::string& root_path) {
    const Json body = api.get("/v1/repositories");
    const Json* listed = js::nullish(&body) ? nullptr : js::get(&body, "repositories");
    if (listed == nullptr || !listed->is_array()) return std::nullopt;
    const std::string wanted = normalize_root(root_path);
    for (const Json& candidate : *listed) {
        const Json* root = js::nullish(&candidate) ? nullptr : js::get(&candidate, "rootPath");
        if (root != nullptr && root->is_string() && normalize_root(root->get<std::string>()) == wanted) return candidate;
    }
    return std::nullopt;
}

/** resolveRegisteredRepository({ cwd, store, run: git }). */
Json resolve_registered_repository(ApiClient& api, const std::string& cwd) {
    std::vector<std::string> candidates{node_path::resolve({cwd})};
    std::string common;
    try {
        common = git(cwd, {"rev-parse", "--git-common-dir"});
    } catch (const std::exception&) {
        throw CliError("'" + cwd + "' is not inside a git repository.");
    }
    candidates.push_back(node_path::dirname(node_path::resolve({cwd, common})));
    for (const std::string& candidate : candidates) {
        if (auto repository = find_repository_by_path(api, candidate)) return *repository;
    }
    throw CliError("Repository is not registered in Revisor: " + candidates.back());
}

std::string string_of(const Json& object, std::string_view key) {
    return js::to_string(js::get(&object, key));
}

/** detail[key] = repository[key] unless undefined (JSON.stringify drops undefined). */
void copy_member(Json& target, std::string_view name, const Json& source, std::string_view key) {
    const Json* value = js::get(&source, key);
    if (value != nullptr) target[std::string(name)] = *value;
}

// ---- branch push (src/branch-push.mjs) --------------------------------------------------------------

std::string assert_branch_name(const std::string& value, const std::string& label) {
    static const js::JsRegex pattern(
        "^(?!-)(?!.*\\.\\.)(?!.*\\/\\/)(?!.*(?:^|\\/)\\.)(?!.*(?:^|\\/)[^/]*\\.lock(?:\\/|$))[A-Za-z0-9._\\/-]+$");
    const std::string branch = js::trim(value);
    const auto ends_with = [&](std::string_view suffix) {
        return branch.size() >= suffix.size() && branch.compare(branch.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (!pattern.test(branch) || ends_with("/") || ends_with(".lock")) {
        throw CliError(label + " '" + value + "' is not a valid branch name.");
    }
    return branch;
}

int run_branch_push(const Args& args, const Env& env, const Io& io) {
    const std::string cwd = option(args, "--repo").value_or(node_path::cwd());
    const std::optional<std::string> branch = option(args, "--branch");
    const std::optional<std::string> remote_branch = option(args, "--remote-branch");
    const bool force_with_lease = has(args, "--force-with-lease");
    const std::optional<std::string> actor = option(args, "--actor");

    ApiClient api(env);
    const Json repository = resolve_registered_repository(api, cwd);
    std::string local_branch;
    if (branch && !branch->empty()) {
        local_branch = assert_branch_name(*branch, "Branch");
    } else {
        local_branch = git(cwd, {"rev-parse", "--abbrev-ref", "HEAD"});
        if (local_branch == "HEAD") throw CliError("HEAD is detached; pass --branch to name the branch to push.");
    }
    const std::string target_branch =
        remote_branch && !remote_branch->empty() ? assert_branch_name(*remote_branch, "Remote branch") : local_branch;
    if (js::equals(js::get(&repository, "baseRef"), target_branch)) {
        throw CliError("'" + target_branch + "' is the reviewed base of " + string_of(repository, "repository")
                       + ". Merge the local PR through Revisor instead of pushing the base directly.");
    }
    const std::string root = string_of(repository, "rootPath");
    const std::string head_sha = git(root, {"rev-parse", "refs/heads/" + local_branch});
    const std::string workflow = resolve_repository_workflow(&repository, env);
    const std::string refspec = "refs/heads/" + local_branch + ":refs/heads/" + target_branch;
    Args options;
    if (force_with_lease) options.push_back("--force-with-lease");

    Json detail = Json::object();
    copy_member(detail, "repository", repository, "repository");
    detail["branch"] = local_branch;
    detail["remoteBranch"] = target_branch;
    detail["headSha"] = head_sha;
    detail["workflow"] = workflow;
    detail["forceWithLease"] = force_with_lease;
    detail["actor"] = actor ? Json(*actor) : Json();
    service_log(env, io.err, "branch_push_started", detail);

    // The authorization is decided once: the publication flags go, the branch flag comes.
    const std::vector<std::string> remove{"REVISOR_PUBLISHING", "ALLOW_MAIN_PUSH"};
    lapilli::process::EnvList overlay{{kBranchPushFlag, "1"}};
    if (workflow == "github") {
        const std::string remote_url =
            assert_github_publish_remote_url(git(root, {"remote", "get-url", "origin"}), string_of(repository, "repository"));
        lapilli::process::EnvList plain = overlay;
        plain.emplace_back("GIT_TERMINAL_PROMPT", "0");
        Args push_args{"push"};
        push_args.insert(push_args.end(), options.begin(), options.end());
        push_args.push_back(remote_url);
        push_args.push_back(refspec);
        const GitRun run = run_git(root, push_args, std::chrono::minutes(2), std::nullopt, &plain, &remove);
        if (!run.ok) {
            const std::string err = js::trim(run.stderr_text);
            throw CliError("Branch push failed: " + (err.empty() ? js::trim(run.stdout_text) : err));
        }
    } else {
        const GitHubAccess access = resolve_github_access(repository, env);
        if (!access.reachable) {
            Json refused = detail;
            refused["reason"] = access.reason;
            service_log(env, io.err, "branch_push_refused", refused, "warn");
            throw CliError("Branch push could not reach GitHub: " + access.reason);
        }
        Args push_args{"push"};
        push_args.insert(push_args.end(), options.begin(), options.end());
        push_args.push_back(github_remote_url(js::get(&repository, "repository")));
        push_args.push_back(refspec);
        run_authenticated_git(root, push_args, access.token, overlay, remove, false);
    }
    service_log(env, io.err, "branch_push_completed", detail);
    io.out << "Pushed " << string_of(repository, "repository") << " " << local_branch << " -> " << target_branch << " ("
           << js::slice_units(head_sha, 12) << ").\n";
    return 0;
}

// ---- the handoff contract (src/push-handoff-contract.mjs) -------------------------------------------

const std::string kZeroSha(40, '0');

struct Update {
    std::string ref;
    std::string old_sha;
    std::string new_sha;
};

struct Handoff {
    std::string id;
    std::string repository;
    std::string cwd;
    std::string reason;
    std::vector<Update> updates;
};

/** Array#sort's default order: UTF-16 code units. */
bool utf16_less(const std::string& left, const std::string& right) {
    return js::to_units(left) < js::to_units(right);
}

void exact_keys(const Json* value, const std::vector<std::string>& keys) {
    std::string wanted_list;
    std::vector<std::string> sorted = keys;
    std::sort(sorted.begin(), sorted.end(), utf16_less);
    for (std::size_t i = 0; i < sorted.size(); ++i) wanted_list += (i ? "," : "") + sorted[i];
    bool ok = value != nullptr && value->is_object();
    if (ok) {
        std::vector<std::string> present;
        for (const auto& item : value->items()) present.push_back(item.key());
        std::sort(present.begin(), present.end(), utf16_less);
        std::string present_list;
        for (std::size_t i = 0; i < present.size(); ++i) present_list += (i ? "," : "") + present[i];
        ok = present_list == wanted_list;
    }
    if (!ok) {
        std::string listed;
        for (std::size_t i = 0; i < keys.size(); ++i) listed += (i ? ", " : "") + keys[i];
        throw CliError("Handoff requires exactly: " + listed);
    }
}

bool is_string_value(const Json& object, const char* key) {
    return object.contains(key) && object.at(key).is_string();
}

Handoff parse_push_handoff(const Json& value) {
    exact_keys(&value, {"id", "repository", "cwd", "reason", "updates"});
    static const js::JsRegex uuid("^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$");
    static const js::JsRegex repository_pattern("^[A-Za-z0-9_.-]+\\/[A-Za-z0-9_.-]+$");
    const auto invalid = [] { throw CliError("Invalid handoff identity, repository, cwd, reason or updates"); };
    if (!is_string_value(value, "id") || !uuid.test(value.at("id").get<std::string>())) invalid();
    if (!is_string_value(value, "repository")) invalid();
    const std::string repository = value.at("repository").get<std::string>();
    if (!repository_pattern.test(repository)) invalid();
    {
        const auto slash = repository.find('/');
        for (const std::string& part : {repository.substr(0, slash), repository.substr(slash + 1)}) {
            if (part == "." || part == "..") invalid();
        }
    }
    if (!is_string_value(value, "cwd") || !node_path::is_absolute(value.at("cwd").get<std::string>())) invalid();
    if (!is_string_value(value, "reason") || js::trim(value.at("reason").get<std::string>()).empty()
        || js::utf16_length(value.at("reason").get<std::string>()) > 4000) {
        invalid();
    }
    const Json& updates = value.at("updates");
    if (!updates.is_array() || updates.empty() || updates.size() > 32) invalid();
    static const js::JsRegex sha("^[a-f0-9]{40}$");
    static const js::JsRegex ref_pattern("^refs\\/(heads|tags)\\/[A-Za-z0-9_/-][A-Za-z0-9_.\\/-]*$");
    Handoff handoff;
    std::set<std::string> seen;
    for (const Json& update : updates) {
        exact_keys(&update, {"ref", "oldSha", "newSha"});
        const auto bad = [] { throw CliError("Invalid, duplicate or deleting handoff ref"); };
        if (!is_string_value(update, "ref")) bad();
        const std::string ref = update.at("ref").get<std::string>();
        if (js::utf16_length(ref) > 1024 || !ref_pattern.test(ref) || ref.find("..") != std::string::npos
            || ref.find("//") != std::string::npos || (!ref.empty() && ref.back() == '.')) {
            bad();
        }
        std::size_t start = 0;
        while (true) {
            const auto slash = ref.find('/', start);
            const std::string part = ref.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
            if (part.empty() || part[0] == '.' || (part.size() >= 5 && part.compare(part.size() - 5, 5, ".lock") == 0)) bad();
            if (slash == std::string::npos) break;
            start = slash + 1;
        }
        if (!is_string_value(update, "oldSha") || !is_string_value(update, "newSha")) bad();
        const std::string old_sha = update.at("oldSha").get<std::string>();
        const std::string new_sha = update.at("newSha").get<std::string>();
        if (!sha.test(old_sha) || !sha.test(new_sha) || new_sha == kZeroSha || old_sha == new_sha || seen.count(ref) != 0) bad();
        seen.insert(ref);
        handoff.updates.push_back({ref, old_sha, new_sha});
    }
    handoff.id = value.at("id").get<std::string>();
    handoff.repository = repository;
    handoff.cwd = node_path::resolve({value.at("cwd").get<std::string>()});
    handoff.reason = value.at("reason").get<std::string>();
    return handoff;
}

Json updates_json(const Handoff& handoff) {
    Json updates = Json::array();
    for (const Update& update : handoff.updates) {
        Json entry = Json::object();
        entry["ref"] = update.ref;
        entry["oldSha"] = update.old_sha;
        entry["newSha"] = update.new_sha;
        updates.push_back(entry);
    }
    return updates;
}

Json handoff_json(const Handoff& handoff) {
    Json value = Json::object();
    value["id"] = handoff.id;
    value["repository"] = handoff.repository;
    value["cwd"] = handoff.cwd;
    value["reason"] = handoff.reason;
    value["updates"] = updates_json(handoff);
    return value;
}

std::string handoff_digest(const Handoff& handoff, const std::string& session_id) {
    Json value = Json::object();
    value["handoff"] = handoff_json(handoff);
    value["sessionId"] = session_id;
    return lapilli::crypto::sha256_hex(lapilli::json::stringify(value));
}

Args handoff_push_args(const Handoff& handoff, const std::string& remote_url) {
    Args args{"push", "--atomic"};
    for (const Update& u : handoff.updates) {
        args.push_back("--force-with-lease=" + u.ref + ":" + (u.old_sha == kZeroSha ? "" : u.old_sha));
    }
    args.push_back(remote_url);
    for (const Update& u : handoff.updates) args.push_back(u.new_sha + ":" + u.ref);
    return args;
}

bool compare_remote_refs(const std::string& output, const Handoff& handoff, bool new_side) {
    std::map<std::string, std::string> refs;
    for (const std::string& line : js::split_lines(js::trim(output))) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        std::string current;
        bool in_space = false;
        for (const char32_t cp : js::code_points(line)) {
            if (js::is_js_space(cp)) {
                if (!in_space) {
                    fields.push_back(current);
                    current.clear();
                }
                in_space = true;
            } else {
                in_space = false;
                if (cp < 0x80) {
                    current += static_cast<char>(cp);
                } else if (cp < 0x800) {
                    current += static_cast<char>(0xC0 | (cp >> 6));
                    current += static_cast<char>(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    current += static_cast<char>(0xE0 | (cp >> 12));
                    current += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    current += static_cast<char>(0x80 | (cp & 0x3F));
                } else {
                    current += static_cast<char>(0xF0 | (cp >> 18));
                    current += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                    current += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    current += static_cast<char>(0x80 | (cp & 0x3F));
                }
            }
        }
        fields.push_back(current);
        refs[fields.size() > 1 ? fields[1] : "undefined"] = fields[0];
    }
    for (const Update& u : handoff.updates) {
        const auto found = refs.find(u.ref);
        const std::string remote = found == refs.end() ? kZeroSha : found->second;
        if (remote != (new_side ? u.new_sha : u.old_sha)) return false;
    }
    return true;
}

// ---- the ledger over the loopback API (src/push-handoff-api-ledger.mjs) -----------------------------

std::optional<Json> ledger_find(ApiClient& api, const std::string& id) {
    try {
        const Json body = api.get("/v1/push-handoffs/" + lapilli::url::encode_uri_component(id), {kDefaultApiTimeout, {}, true});
        const Json* handoff = js::nullish(&body) ? nullptr : js::get(&body, "handoff");
        if (js::nullish(handoff)) return std::nullopt;
        return *handoff;
    } catch (const ApiError& error) {
        if (error.status() == 404) return std::nullopt;
        throw;
    }
}

bool ledger_create(ApiClient& api, const Handoff& handoff, const std::string& session_id, const std::string& digest,
                   const std::string& now) {
    Json body = Json::object();
    body["handoff"] = handoff_json(handoff);
    body["sessionId"] = session_id;
    body["digest"] = digest;
    body["now"] = now;
    const Json answer = api.post("/v1/push-handoffs", body);
    const Json* created = js::nullish(&answer) ? nullptr : js::get(&answer, "created");
    return created != nullptr && created->is_boolean() && created->get<bool>();
}

void ledger_transition(ApiClient& api, const std::string& id, const std::string& from, const std::string& to,
                       const Json& detail, const std::string& now) {
    Json body = Json::object();
    body["from"] = from;
    body["to"] = to;
    body["detail"] = detail;
    body["now"] = now;
    try {
        api.post("/v1/push-handoffs/" + lapilli::url::encode_uri_component(id) + "/transition", body);
    } catch (const ApiError& error) {
        if (error.status() == 409) throw CliError("Handoff ownership changed; refusing publication");
        throw;
    }
}

/** A ledger row as Node holds it (null when absent). */
const Json& row_or_throw(const std::optional<Json>& row, std::string_view key) {
    if (!row) js::throw_type_error("Cannot read properties of null (reading '" + std::string(key) + "')");
    return *row;
}

Json summary(const Json& row) {
    Json out = Json::object();
    copy_member(out, "id", row, "id");
    const Json* document = js::get(&row, "document");
    const Json* repository = js::get_strict(document, "repository", "row.document");
    if (repository != nullptr) out["repository"] = *repository;
    copy_member(out, "status", row, "status");
    copy_member(out, "detail", row, "detail");
    copy_member(out, "updatedAt", row, "updated_at");
    return out;
}

// ---- Cc approval (src/push-handoff-approval.mjs, src/push-handoff-http.mjs) -------------------------

Json read_approval_json(const std::string& address, const Json* body, int timeout_ms) {
    const auto url = lapilli::url::parse(address);
    if (!url) js::throw_type_error("Invalid URL");
    if (url->protocol != "http:" || url->hostname != "127.0.0.1" || !url->username.empty() || !url->password.empty()) {
        throw CliError("Approval transport requires plain loopback HTTP");
    }
    lapilli::http::ClientRequest request;
    request.method = body != nullptr ? "POST" : "GET";
    request.url = url->href();
    request.headers.emplace_back("content-type", "application/json");
    if (body != nullptr) request.body = lapilli::json::stringify(*body);
    request.redirect = lapilli::http::RedirectMode::manual;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    request.connect_timeout = std::chrono::milliseconds(timeout_ms);
    request.max_body = 1048576;
    lapilli::http::FetchFailure failure;
    const auto response = lapilli::http::try_fetch(request, &failure);
    if (!response) {
        using Kind = lapilli::http::FetchErrorKind;
        switch (failure.kind) {
        case Kind::timeout: throw CliError("Approval deadline exceeded");
        case Kind::too_large: throw CliError("Approval response too large");
        case Kind::connect:
            throw CliError("connect ECONNREFUSED " + url->hostname + ":" + (url->port.empty() ? "80" : url->port));
        default: throw CliError(failure.message);
        }
    }
    if (response->status != 200) throw CliError("Approval HTTP " + std::to_string(response->status));
    std::string text = response->body;
    if (js::decode_utf8_lossy(text) != text) throw CliError("Invalid approval JSON");
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    try {
        return parse_js_json(text);
    } catch (const std::exception&) {
        throw CliError("Invalid approval JSON");
    }
}

std::string approval_endpoint(const std::string& cwd, const std::string& session_id) {
    static const js::JsRegex pattern("^[A-Za-z0-9_-]{1,160}$");
    if (!pattern.test(session_id)) throw CliError("A Cc session ID is required for the handoff");
    return "http://127.0.0.1:" + std::to_string(catalog::resolve_service_port(cwd, "concordia")) + "/v1/sessions/"
           + lapilli::url::encode_uri_component(session_id);
}

Json request_handoff_approval(const std::string& endpoint, const Handoff& handoff, const std::string& remote_url) {
    Json updates = Json::array();
    for (const Update& u : handoff.updates) {
        Json entry = Json::object();
        entry["localRef"] = u.new_sha;
        entry["localSha"] = u.new_sha;
        entry["remoteRef"] = u.ref;
        entry["remoteSha"] = u.old_sha;
        updates.push_back(entry);
    }
    Json push = Json::object();
    push["remoteName"] = "origin";
    push["remoteUrl"] = remote_url;
    push["updates"] = updates;
    Json body = Json::object();
    body["cwd"] = handoff.cwd;
    body["push"] = push;
    const Json result = read_approval_json(endpoint + "/push-check", &body, 660000);
    const Json* allowed = js::get_strict(&result, "allowed", "result");
    const Json* reason = js::get(&result, "reason");
    if (allowed == nullptr || !allowed->is_boolean() || !allowed->get<bool>() || !js::equals(reason, kApprovedReason)) {
        throw CliError("Cc did not approve this exact WARNING operation");
    }
    Json approval = Json::object();
    approval["reason"] = *reason;
    return approval;
}

void verify_handoff_session(const std::string& endpoint, const Handoff& handoff, const std::string& branch,
                            const std::string& remote_url) {
    const Json result = read_approval_json(endpoint, nullptr, 15000);
    const Json* session = js::get_strict(&result, "session", "result");
    const auto norm = [](const Json* value) {
        std::string text = js::to_string(value);
        std::replace(text.begin(), text.end(), '\\', '/');
        while (!text.empty() && text.back() == '/') text.pop_back();
        return js::to_lower_case(text);
    };
    const auto norm_text = [&](const std::string& text) {
        const Json value(text);
        return norm(&value);
    };
    if (!js::truthy(session) || !js::equals(js::get(session, "status"), "active")
        || norm(js::get(session, "repo_path")) != norm_text(handoff.cwd) || !js::equals(js::get(session, "branch"), branch)
        || norm(js::get(session, "repo_origin")) != norm_text(remote_url)) {
        throw CliError("Cc session binding changed; refusing handoff publication");
    }
}

// ---- one approved publication (src/push-handoff.mjs) ------------------------------------------------

struct LocalCheckout {
    std::string origin;
    std::string branch;
};

LocalCheckout verify_local(const Handoff& handoff, const Json& repository) {
    const std::string origin = git(handoff.cwd, {"remote", "get-url", "origin"});
    if (origin != github_remote_url(js::get(&repository, "repository"))) {
        throw CliError("Handoff requires the registered canonical HTTPS origin");
    }
    for (const Update& u : handoff.updates) {
        git(handoff.cwd, {"check-ref-format", u.ref});
        const std::string type = git(handoff.cwd, {"cat-file", "-t", u.new_sha});
        const bool branch = u.ref.rfind("refs/heads/", 0) == 0;
        if (branch ? type != "commit" : (type != "commit" && type != "tag")) {
            throw CliError("Handoff target is not a branch commit or release tag");
        }
        if (type == "tag") {
            static const js::JsRegex tag_line("^tag (.+)$", "m");
            const auto match = tag_line.exec(git(handoff.cwd, {"cat-file", "-p", u.new_sha}));
            const std::optional<std::string> name = match ? match->groups[1] : std::nullopt;
            if (name != std::optional<std::string>(u.ref.substr(std::string("refs/tags/").size()))) {
                throw CliError("Annotated tag name differs from destination");
            }
        }
    }
    return {origin, git(handoff.cwd, {"branch", "--show-current"})};
}

std::string real_path(const std::string& path) {
    std::error_code code;
    const auto resolved = std::filesystem::canonical(lapilli::fs::from_utf8(path), code);
    if (code) throw CliError("ENOENT: no such file or directory, realpath '" + path + "'");
    return lapilli::fs::to_utf8(resolved);
}

std::string state_anchor_path(const Env& env) {
    if (auto configured = env.get("REVISOR_DB_PATH")) return *configured;
    return node_path::join({node_path::dirname(config::resolve_config_path(env)), "revisor.db"});
}

Json publish_push_handoff(const Json& input, const std::string& session_id, ApiClient& api, const Env& env,
                          const std::string& lock_path, bool reconcile) {
    const Handoff handoff = parse_push_handoff(input);
    const std::string endpoint = approval_endpoint(handoff.cwd, session_id);
    const std::string digest = handoff_digest(handoff, session_id);
    const auto iso = [] { return js::iso_now(); };
    const std::optional<Json> existing = ledger_find(api, handoff.id);
    if (existing && !js::equals(js::get(&*existing, "digest"), digest)) {
        throw CliError("Handoff ID already belongs to different content or session");
    }
    if (existing && !reconcile) return summary(*existing);
    if (!existing && reconcile) throw CliError("No recorded handoff to reconcile");
    const Json repository = resolve_registered_repository(api, handoff.cwd);
    if (!js::equals(js::get(&repository, "repository"), handoff.repository) || resolve_repository_workflow(&repository, env) != "revisor") {
        throw CliError("Handoff requires a matching registered Revisor repository");
    }
    const std::string root = string_of(repository, "rootPath");
    const std::string common = git(handoff.cwd, {"rev-parse", "--git-common-dir"});
    const std::string body_common = git(root, {"rev-parse", "--git-common-dir"});
    if (real_path(node_path::resolve({handoff.cwd, common})) != real_path(node_path::resolve({root, body_common}))) {
        throw CliError("Handoff source does not share the registered object database");
    }
    const std::string remote_url = github_remote_url(js::get(&repository, "repository"));
    const auto remote = [&](const GitHubAccess& access, const Args& args) {
        return run_authenticated_git(root, args, access.token, {}, {}, true);
    };
    const auto observe = [&](const GitHubAccess& access) {
        Args args{"ls-remote", "--refs", remote_url};
        for (const Update& u : handoff.updates) args.push_back(u.ref);
        return remote(access, args);
    };
    const auto access_for = [&] {
        const GitHubAccess access = resolve_github_access(repository, env);
        if (!access.reachable) throw CliError(access.reason);
        return access;
    };
    Json result;
    if (reconcile) {
        with_file_lock(lock_path, [&] {
            const std::optional<Json> row = ledger_find(api, handoff.id);
            const Json& current = row_or_throw(row, "status");
            const Json* status = js::get(&current, "status");
            if (!js::equals(status, "attempting") && !js::equals(status, "unknown")) {
                result = summary(current);
                return;
            }
            const std::string refs = observe(access_for());
            const bool matched = compare_remote_refs(refs, handoff, true);
            Json detail = Json::object();
            const Json* previous = js::get(&current, "detail");
            if (previous != nullptr && previous->is_object()) detail = *previous;
            detail["reconciliation"] = matched ? "all desired refs observed" : "refs differ; no automatic retry";
            detail["remoteRefs"] = refs;
            detail["localSynchronizationRequired"] = matched;
            ledger_transition(api, handoff.id, js::to_string(status), matched ? "published" : "unknown", detail, iso());
            result = summary(row_or_throw(ledger_find(api, handoff.id), "document"));
        }, "publication");
        return result;
    }
    const LocalCheckout local = verify_local(handoff, repository);
    verify_handoff_session(endpoint, handoff, local.branch, remote_url);
    if (!ledger_create(api, handoff, session_id, digest, iso())) {
        const std::optional<Json> row = ledger_find(api, handoff.id);
        if (!js::equals(js::get(&row_or_throw(row, "digest"), "digest"), digest)) {
            throw CliError("Handoff ID content raced with another caller");
        }
        return summary(*row);
    }
    std::string state = "awaiting_approval";
    try {
        const Json approval = request_handoff_approval(endpoint, handoff, remote_url);
        const long long approved_at = js::now_millis();
        const auto approved_detail = [&] {
            Json detail = Json::object();
            detail["approval"] = approval;
            detail["approvedAt"] = approved_at;
            detail["sessionId"] = session_id;
            return detail;
        };
        ledger_transition(api, handoff.id, state, "approved", approved_detail(), iso());
        state = "approved";
        with_file_lock(lock_path, [&] {
            const std::optional<Json> current = find_repository_by_path(api, root);
            if (!current || !js::strict_equals(js::get(&*current, "repository"), js::get(&repository, "repository"))
                || !js::strict_equals(js::get(&*current, "baseRef"), js::get(&repository, "baseRef"))
                || resolve_repository_workflow(&*current, env) != "revisor") {
                throw CliError("Repository registration changed");
            }
            const LocalCheckout checkout = verify_local(handoff, repository);
            if (checkout.branch != local.branch) throw CliError("Checkout changed during approval");
            verify_handoff_session(endpoint, handoff, local.branch, remote_url);
            const GitHubAccess access = access_for();
            if (!compare_remote_refs(observe(access), handoff, false)) {
                throw CliError("Remote refs differ from the approved expected SHAs; obtain fresh approval");
            }
            if (js::now_millis() - approved_at > 120000) throw CliError("Handoff approval expired before publication");
            ledger_transition(api, handoff.id, state, "attempting", approved_detail(), iso());
            state = "attempting";
            remote(access, handoff_push_args(handoff, remote_url));
            if (!compare_remote_refs(observe(access), handoff, true)) {
                throw CliError("Push returned but desired remote refs could not be confirmed");
            }
            Json published = approved_detail();
            published["localSynchronizationRequired"] = true;
            ledger_transition(api, handoff.id, state, "published", published, iso());
            state = "published";
            result = summary(row_or_throw(ledger_find(api, handoff.id), "document"));
        }, "publication");
        return result;
    } catch (...) {
        if (state != "published") {
            Json detail = Json::object();
            detail["phase"] = state;
            detail["reason"] = state == "attempting" ? "Publication outcome requires read-only reconciliation"
                                                     : "Approval or preflight failed";
            ledger_transition(api, handoff.id, state, state == "attempting" ? "unknown" : "rejected", detail, iso());
        }
        throw;
    }
}

int run_handoff(const Args& args, const Env& env, const Io& io) {
    for (const char* flag : {"--branch", "--remote-branch", "--force-with-lease", "--repo", "--actor"}) {
        if (has(args, flag)) throw CliError("Handoff cannot be combined with branch push options");
    }
    const std::optional<std::string> path = option(args, "--handoff");
    const std::optional<std::string> session_id = option(args, "--session-id");
    if (!path || path->empty() || !session_id || session_id->empty()) {
        throw CliError("push --handoff requires a file and --session-id");
    }
    std::error_code code;
    const auto native = lapilli::fs::from_utf8(*path);
    if (std::filesystem::is_directory(native, code)) throw CliError("EISDIR: illegal operation on a directory, read");
    const auto read = lapilli::fs::read_file(native, std::size_t{1} << 31);
    if (read.status == lapilli::fs::ReadStatus::missing) throw CliError("ENOENT: no such file or directory, open '" + *path + "'");
    if (read.status != lapilli::fs::ReadStatus::ok) throw CliError("EACCES: permission denied, open '" + *path + "'");
    if (read.bytes.size() > 65536) throw CliError("Handoff exceeds 64 KiB");
    std::string text = read.bytes;
    if (js::decode_utf8_lossy(text) != text) js::throw_type_error("The encoded data was not valid for encoding utf-8");
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    const Json input = parse_js_json(text);
    ApiClient api(env);
    const Json result =
        publish_push_handoff(input, *session_id, api, env, state_anchor_path(env) + ".publication", has(args, "--reconcile"));
    const Json* status = js::get(&result, "status");
    const bool published = js::equals(status, "published");
    if (has(args, "--json")) {
        io.out << lapilli::json::stringify(result, 2) << "\n";
    } else {
        io.out << "Handoff " << js::to_string(js::get(&result, "id")) << ": " << js::to_string(status) << ". "
               << (published ? "Remote refs confirmed; local checkout/tag synchronization remains required."
                             : "No automatic retry; inspect or reconcile this request.")
               << "\n";
    }
    return published ? 0 : 1;
}

} // namespace

int run_push_command(const Args& args, const Env& env, const Io& io) {
    if (has(args, "--handoff")) return run_handoff(args, env, io);
    return run_branch_push(args, env, io);
}

} // namespace revisor::cli
