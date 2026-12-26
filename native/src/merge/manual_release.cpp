// Domain: remote-publication
#include "merge/manual_release.hpp"

#include "cli/config_store.hpp"
#include "cli/local_pr_commands.hpp"
#include "cli/simple_commands.hpp"
#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "logic/leakage.hpp"
#include "merge/release_version.hpp"
#include "worker/local_reporter.hpp"
#include "worker/notices.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <memory>

#include <set>

namespace revisor::merge {
namespace {

constexpr const char* kManifest = "package.json";
constexpr const char* kWorkflowGitHub = "github";
const std::string kZeroWidthSpace = "\xE2\x80\x8B";

std::string json_string(const std::string& value) { return lapilli::json::stringify(Json(value)); }

std::string ascii_lower(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

std::string encode_utf8(const std::u32string& points) {
    std::string out;
    for (char32_t cp : points) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

/** publicText: redacted, one line, with @everyone / @here and <@ defused. */
std::string public_text(const std::string& value) {
    const std::string redacted = logic::redact_secret_lines(value);
    // /\s+/g -> " " over code points, then trim.
    const std::vector<char32_t> points = js::code_points(redacted);
    std::u32string spaced;
    bool in_space = false;
    for (char32_t point : points) {
        if (js::is_js_space(point)) {
            if (!in_space) spaced.push_back(U' ');
            in_space = true;
        } else {
            spaced.push_back(point);
            in_space = false;
        }
    }
    std::size_t begin = 0, end = spaced.size();
    while (begin < end && spaced[begin] == U' ') ++begin;
    while (end > begin && spaced[end - 1] == U' ') --end;
    std::string text = encode_utf8(spaced.substr(begin, end - begin));
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '@') {
            const std::string rest = ascii_lower(text.substr(i + 1, 8));
            const std::size_t length = rest.rfind("everyone", 0) == 0 ? 8 : rest.rfind("here", 0) == 0 ? 4 : 0;
            if (length > 0) {
                out += "@" + kZeroWidthSpace + text.substr(i + 1, length);
                i += 1 + length;
                continue;
            }
        }
        if (text.compare(i, 2, "<@") == 0) {
            out += "<" + kZeroWidthSpace + "@";
            i += 2;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

std::string tracked_git(const std::string& root, const worker::Args& args) { return worker::git(root, args); }

} // namespace

Json resolve_manual_release_channel(const Json& repository, const cli::Env& env, const Json* github_release) {
    const std::string workflow = cli::resolve_repository_workflow(&repository, env);
    const bool available = workflow != kWorkflowGitHub;
    if (github_release == nullptr || github_release->is_discarded() || github_release->is_null()) {
        return Json{{"workflow", workflow}, {"githubRelease", available}, {"githubReleaseAvailable", available}};
    }
    const bool wanted = github_release->is_boolean() && github_release->get<bool>();
    if (wanted && !available) {
        throw cli::CliError(js::to_string(js::get(&repository, "repository")) +
                            " uses the GitHub workflow, which publishes tags without the GitHub App; "
                            "a GitHub Release cannot be created. Publish with githubRelease=false.");
    }
    return Json{{"workflow", workflow}, {"githubRelease", wanted}, {"githubReleaseAvailable", available}};
}

Json sync_package_version(const std::string& root_path, const std::string& version) {
    const std::string path = node_path::join({root_path, kManifest});
    std::string source;
    try {
        source = js::decode_utf8_lossy(lapilli::fs::read_file_or_throw(lapilli::fs::from_utf8(path), std::size_t{1} << 30));
    } catch (...) {
        return Json{{"synced", false}, {"reason", "no package.json"}};
    }
    if (tracked_git(root_path, {"ls-files", "--", kManifest}) != kManifest) {
        return Json{{"synced", false}, {"reason", "package.json is not tracked"}};
    }
    Json manifest;
    try {
        manifest = js::parse_json(source);
    } catch (...) {
        return Json{{"synced", false}, {"reason", "package.json is not valid JSON"}};
    }
    const Json* current = manifest.is_object() ? js::get(&manifest, "version") : nullptr;
    if (current == nullptr || !current->is_string() || current->get<std::string>().empty()) {
        return Json{{"synced", false}, {"reason", "package.json declares no version"}};
    }
    const std::string from = current->get<std::string>();
    if (from == version) return Json{{"synced", false}, {"from", from}, {"reason", "already current"}};
    // Only the version field changes: a parse and stringify would rewrite the whole file.
    const std::string needle = "\"version\": " + json_string(from);
    const std::size_t at = source.find(needle);
    if (at == std::string::npos) return Json{{"synced", false}, {"reason", "the version field could not be located"}};
    const std::string updated = source.substr(0, at) + "\"version\": " + json_string(version) + source.substr(at + needle.size());
    lapilli::fs::write_file(lapilli::fs::from_utf8(path), updated, false);
    // Only package.json, so no other uncommitted change rides along.
    worker::git(root_path, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost", "commit", "--no-verify",
                            "--only", "-m", "chore(release): follow Revisor version " + version, "--", kManifest});
    return Json{{"synced", true}, {"from", from}, {"to", version}};
}

namespace {

/** `git log` of the range. A failure that comes from a version the caller named has a code. */
std::string log_of_changes(const std::string& root, const std::string& range, const std::vector<std::string>& named) {
    try {
        return worker::git(root, {"log", "--format=%H%x09%s", range});
    } catch (const worker::WorkspaceError& error) {
        if (!error.exit_code() || !error.code().empty()) throw;
        for (const std::string& version : named) {
            try {
                (void)worker::git(root, {"rev-parse", "--verify", "--quiet", version + "^{commit}"});
            } catch (const worker::WorkspaceError& missing) {
                if (!missing.exit_code()) break;
                throw worker::WorkspaceError(error.what(), error.exit_code(), error.name(), failure_code::revision_not_found);
            }
        }
        throw;
    }
}

} // namespace

Json collect_repository_changes(const Json& repository, const std::optional<std::string>& from,
                                const std::optional<std::string>& to, const Json& pull_requests, const ListTags& list_tags) {
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const std::string base_ref = js::to_string(js::get(&repository, "baseRef"));
    const std::string name = js::to_string(js::get(&repository, "repository"));
    for (const auto& [value, label] : {std::pair{from, "from"}, {to, "to"}}) {
        if (!value || value->empty()) continue;
        try {
            worker::assert_safe_ref(*value, label);
        } catch (const worker::WorkspaceError& error) {
            throw worker::WorkspaceError(error.what(), std::nullopt, "Error", failure_code::invalid_argument);
        }
    }
    const std::string target = to ? *to : worker::git(root, {"rev-parse", base_ref});
    const std::optional<std::string> previous = from ? from : latest_release_tag(list_tags(root, base_ref));
    // `from` may be "": Node keeps it (??) and then treats it as falsy.
    const bool has_previous = previous && !previous->empty();
    std::vector<std::string> named;
    if (from && has_previous) named.push_back(*from);
    if (to) named.push_back(*to);
    const std::string log = log_of_changes(root, has_previous ? *previous + ".." + target : target, named);
    Json commits = Json::array();
    std::vector<ReleaseChange> changes;
    std::set<std::string> shas;
    for (const std::string& line : js::split_lines(log)) {
        if (line.empty()) continue;
        const std::size_t tab = line.find('\t');
        const std::string sha = tab == std::string::npos ? line : line.substr(0, tab);
        std::string subject;
        if (tab != std::string::npos) {
            const std::size_t next = line.find('\t', tab + 1);
            subject = line.substr(tab + 1, next == std::string::npos ? std::string::npos : next - tab - 1);
        }
        std::string text = public_text(subject);
        if (text.empty()) text = "Untitled change";
        commits.push_back(Json{{"sha", sha}, {"subject", text}});
        changes.push_back({sha, text});
        shas.insert(sha);
    }
    // The merged local PRs whose merge commit is in this range; dates or tags would pull in the whole history.
    Json merged = Json::array();
    for (const Json& pull_request : pull_requests) {
        const Json* repo = js::get(&pull_request, "repository");
        const Json* commit = js::get(&pull_request, "mergeCommitSha");
        if (!js::is_string(repo) || repo->get<std::string>() != name) continue;
        if (js::to_string(js::get(&pull_request, "status")) != "merged") continue;
        if (!js::is_string(commit) || shas.count(commit->get<std::string>()) == 0) continue;
        Json entry = Json::object();
        const Json* number = js::get(&pull_request, "number");
        if (number != nullptr && !number->is_discarded()) entry["number"] = *number;
        const Json* title = js::get(&pull_request, "title");
        const Json* author = js::get(&pull_request, "author");
        entry["title"] = public_text(js::nullish(title) ? std::string() : js::to_string(title));
        entry["author"] = public_text(js::nullish(author) ? std::string() : js::to_string(author));
        const Json* merged_at = js::get(&pull_request, "mergedAt");
        entry["mergedAt"] = js::nullish(merged_at) ? Json(nullptr) : *merged_at;
        merged.push_back(entry);
    }
    std::string markdown;
    if (has_previous) {
        markdown = compose_release_notes(name, js::slice_units(target, 12), previous, "minor", changes);
    } else {
        for (std::size_t i = 0; i < changes.size(); ++i) {
            if (i > 0) markdown += "\n";
            markdown += "- " + changes[i].subject + " (`" + js::slice_units(changes[i].sha, 12) + "`)";
        }
    }
    std::string notice = "[" + name + "] " + js::slice_units(previous ? *previous : "initial", 12) + " \xE2\x86\x92 " +
                         js::slice_units(target, 12);
    for (std::size_t i = 0; i < merged.size() && i < 10; ++i) {
        const Json* number = js::get(&merged[i], "number");
        notice += "\n#" + (number == nullptr ? std::string("undefined") : js::to_string(number)) + " " +
                  merged[i]["title"].get<std::string>();
    }
    return Json{{"from", previous ? Json(*previous) : Json(nullptr)},
                {"to", target},
                {"commits", commits},
                {"pullRequests", merged},
                {"markdown", markdown},
                {"notice", public_text(notice)}};
}

Json publish_manual_release(const ManualReleaseRequest& request) {
    const Json& repository = request.repository;
    const std::string name = js::to_string(js::get(&repository, "repository"));
    const std::string root = js::to_string(js::get(&repository, "rootPath"));
    const std::string base_ref = js::to_string(js::get(&repository, "baseRef"));
    const Json channel = resolve_manual_release_channel(repository, request.env, &request.github_release);
    const std::string branch = worker::git(root, {"symbolic-ref", "--short", "HEAD"});
    if (branch != base_ref) {
        throw cli::CliError("Immediate release requires '" + base_ref + "' to be checked out (found '" + branch + "').");
    }
    const std::string current_version = cli::read_local_version(root, false);
    if (current_version != request.expected_version) {
        throw cli::CliError("Version changed from '" + request.expected_version + "' to '" + current_version +
                            "'; refresh before publishing.");
    }
    const std::string current_tag = "v" + current_version;
    const std::string tag = next_manual_release_tag(current_version, request.kind);
    const auto head_sha = [&] { return worker::git(root, {"rev-parse", "--verify", "refs/heads/" + base_ref}); };
    const std::string pre_sync_sha = head_sha();
    // The GitHub Workflow builds no App: released tags are the local ones, and the push itself refuses a clash.
    const bool via_app = channel["workflow"].get<std::string>() != kWorkflowGitHub;
    std::shared_ptr<GitHubClient> client = via_app ? request.create_client(request.env) : nullptr;
    const std::string token = via_app ? client->installation_token(name) : std::string();
    std::vector<std::string> released = list_local_release_tags(root, base_ref);
    if (via_app) {
        for (std::string& remote : list_remote_release_tags(name, root, token, request.env, request.remote_git)) {
            released.push_back(std::move(remote));
        }
    }
    const std::optional<std::string> latest = latest_release_tag(released);
    if (latest && *latest != current_tag && *latest != tag) {
        throw cli::CliError("Local version '" + current_tag + "' does not match the latest release '" + *latest + "'.");
    }
    std::vector<std::string> others;
    for (const std::string& candidate : released) {
        if (candidate != tag) others.push_back(candidate);
    }
    const std::optional<std::string> previous_tag = latest_release_tag(others);
    // package.json follows before the tag, so the atomic push carries its commit with the base.
    const Json package_sync = sync_package_version(root, tag.substr(1));
    const std::string base_sha = head_sha();
    const bool synced = package_sync.value("synced", false);
    const auto rollback_package_sync = [&] {
        if (!synced) return;
        std::string now_head;
        try {
            now_head = head_sha();
        } catch (...) {
            return;
        }
        if (now_head != base_sha) return;
        try {
            worker::git(root, {"reset", "--hard", pre_sync_sha});
        } catch (...) {
        }
    };
    bool created_tag = false;
    const auto rollback_created_tag = [&] {
        if (!created_tag) return;
        try {
            forget_prepared_release_tag(root, tag, base_sha);
        } catch (...) {
        }
    };
    ManualReleaseNotes notes_input;
    notes_input.title = request.title;
    notes_input.body = request.notes;
    notes_input.repository = name;
    notes_input.current_version = current_version;
    notes_input.tag = tag;
    notes_input.previous_tag = previous_tag;
    notes_input.kind = request.kind;
    notes_input.commit_sha = base_sha;
    const std::string release_notes = compose_manual_release_notes(notes_input);
    try {
        const Json leakage = logic::scan_text_for_leaks(release_notes, "release-notes");
        const int findings = leakage.value("totalFindings", 0);
        if (findings > 0) {
            throw cli::CliError("Release Notes contain " + std::to_string(findings) +
                                " potential information leakage finding(s).");
        }
        created_tag = create_local_release_tag(root, base_sha, tag, tag + ": " + request.title);
        if (via_app) {
            PushRequest push;
            push.repository = name;
            push.root_path = root;
            push.base_ref = base_ref;
            push.expected_base_sha = base_sha;
            push.merge_commit_sha = base_sha;
            push.tag = tag;
            push.token = token;
            push.env = request.env;
            push.remote_git = request.remote_git;
            push_release_atomically(push);
        } else {
            PlainPushRequest push;
            push.repository = name;
            push.root_path = root;
            // A manual release runs in the registered checkout, so origin is that checkout's.
            push.registered_root_path = root;
            push.base_ref = base_ref;
            push.merge_commit_sha = base_sha;
            push.tag = tag;
            push.env = request.env;
            request.plain_push(push);
        }
    } catch (...) {
        rollback_created_tag();
        rollback_package_sync();
        throw;
    }
    Json release(nullptr);
    if (channel["githubRelease"].get<bool>()) {
        release = client->release_by_tag(name, tag);
        if (release.is_null()) {
            release = client->create_release(name, Json{{"tag_name", tag},
                                                        {"target_commitish", base_sha},
                                                        {"name", tag + " \xE2\x80\x94 " + request.title},
                                                        {"body", release_notes},
                                                        {"draft", false},
                                                        {"prerelease", false}});
        }
    }
    cli::write_local_version(root, tag);
    const Json* html_url = release.is_object() ? js::get(&release, "html_url") : nullptr;
    const bool safe_url = html_url != nullptr && html_url->is_string() && html_url->get<std::string>().rfind("https://", 0) == 0;
    Json result{{"repository", repository.contains("repository") ? repository["repository"] : Json()},
                {"previousVersion", current_version},
                {"version", tag.substr(1)},
                {"tag", tag},
                {"commitSha", base_sha},
                {"workflow", channel["workflow"]},
                {"githubRelease", channel["githubRelease"]},
                {"packageVersionSync", package_sync},
                // Only an absolute https URL may reach the UI's href.
                {"releaseUrl", safe_url ? *html_url : Json(nullptr)}};
    // The published tag is the transaction boundary: a notice that fails never fails the release.
    try {
        std::string text = "[" + name + "] Release " + tag;
        for (const std::string& part : {request.title, js::slice_units(release_notes, 800),
                                        safe_url ? html_url->get<std::string>() : std::string()}) {
            if (!part.empty()) text += "\n" + part;
        }
        const Json event{{"repository", repository},
                                {"event", "release"},
                                {"text", text},
                                {"kind", request.kind},
                                {"tag", tag},
                                {"previousTag", previous_tag ? Json(*previous_tag) : Json(nullptr)},
                                {"version", result["version"]},
                                {"title", request.title},
                                {"notice", text},
                                {"releaseUrl", result["releaseUrl"]},
                                {"publishedAt", request.now ? request.now() : js::iso_now()}};
        if (request.notify) {
            request.notify(event);
        } else {
            worker::notify_repository_event(event, worker::default_repository_notify_deps(request.env, request.cwd));
        }
    } catch (...) {
    }
    return result;
}

} // namespace revisor::merge
