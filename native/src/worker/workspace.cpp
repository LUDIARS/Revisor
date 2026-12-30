// Domain: local-workspace
#include "worker/workspace.hpp"

#include "worker/review_checkout.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"
#include "logic/change_classification.hpp"
#include "worker/process.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace revisor::worker {
namespace {

namespace stdfs = std::filesystem;

const Args kNoLfsFilterArgs = {
    "-c", "filter.lfs.process=", "-c", "filter.lfs.smudge=", "-c", "filter.lfs.clean=", "-c", "filter.lfs.required=false",
};

std::string git_subcommand(const Args& args) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-c" || args[i] == "--config-env") {
            ++i;
            continue;
        }
        if (args[i].rfind('-', 0) == 0) continue;
        return args[i];
    }
    return args.empty() ? "" : args[0];
}

std::string run_git(const std::string& cwd, const Args& args, int timeout_ms, const Args& config_args = {}) {
    ProcessRequest request;
    request.command = "git";
    request.args = config_args;
    request.args.insert(request.args.end(), args.begin(), args.end());
    request.cwd = cwd;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    const ProcessResult result = run_process(request);
    if (!result.ok) {
        const std::string err = js::trim(result.stderr_text);
        throw WorkspaceError("git " + git_subcommand(args) + " failed: " + (err.empty() ? js::trim(result.stdout_text) : err),
                             result.exit_code);
    }
    return js::trim(result.stdout_text);
}

bool is_unavailable_lfs_filter(const std::string& message) {
    static const js::JsRegex lfs(R"((?:git-lfs|git lfs|filter(?:\.|\s+|['"])+lfs|lfs filter))", "i");
    static const js::JsRegex failure(R"((?:cannot|failed|fork|no such file|not found|not installed|not recognized|unable))", "i");
    return lfs.test(message) && failure.test(message);
}

std::string git_with_lfs_fallback(const std::string& cwd, const Args& args, int timeout_ms = 120'000) {
    try {
        return git(cwd, args, timeout_ms);
    } catch (const WorkspaceError& error) {
        if (!is_unavailable_lfs_filter(error.what())) throw;
        return git_without_lfs(cwd, args, timeout_ms);
    }
}

std::vector<std::string> split(const std::string& text, std::string_view separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t at = text.find(separator, start);
        if (at == std::string::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, at - start));
        start = at + separator.size();
    }
}

/** split(/\r?\n/) */
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines = split(text, "\n");
    for (std::string& line : lines) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
    }
    return lines;
}

/** parseWorktreeList: each block's "worktree" and "branch" values. */
std::vector<std::map<std::string, std::string>> parse_worktree_list(const std::string& output) {
    // output.split(/\r?\n\r?\n/)
    std::vector<std::string> blocks;
    {
        std::size_t start = 0;
        std::size_t i = 0;
        while (i < output.size()) {
            std::size_t j = i;
            if (output[j] == '\r') ++j;
            if (j < output.size() && output[j] == '\n') {
                std::size_t k = j + 1;
                if (k < output.size() && output[k] == '\r') ++k;
                if (k < output.size() && output[k] == '\n') {
                    blocks.push_back(output.substr(start, i - start));
                    start = k + 1;
                    i = start;
                    continue;
                }
            }
            ++i;
        }
        blocks.push_back(output.substr(start));
    }
    std::vector<std::map<std::string, std::string>> records;
    for (const std::string& block : blocks) {
        std::map<std::string, std::string> record;
        bool has_worktree = false;
        for (const std::string& line : split_lines(block)) {
            if (line.empty()) continue;
            const std::size_t space = line.find(' ');
            if (space == std::string::npos) {
                // A bare flag (e.g. "detached") is `true` in Node: never a string worktree / branch.
                record.erase(line);
                if (line == "worktree") has_worktree = false;
                continue;
            }
            const std::string key = line.substr(0, space);
            record[key] = line.substr(space + 1);
            if (key == "worktree") has_worktree = true;
        }
        if (has_worktree) records.push_back(std::move(record));
    }
    return records;
}

void assert_head_worktree_clean(const std::string& repo_path, const std::string& head_ref) {
    const auto checked_out_at = branch_worktree(repo_path, head_ref);
    if (!checked_out_at) return;
    if (!tracked_changes(*checked_out_at).empty()) {
        throw WorkspaceError("The head branch worktree has uncommitted changes: " + *checked_out_at);
    }
}

bool same_sha(const std::string& a, const std::string& b) { return js::to_lower_case(a) == js::to_lower_case(b); }

bool has_autofix_trailer(const std::string& body) {
    for (const std::string& line : split_lines(body)) {
        if (js::trim(line) == kAutofixTrailer) return true;
    }
    return false;
}

std::string os_tmpdir() {
    const auto env = lapilli::process::current_environment();
    const auto get = [&](std::string_view name) -> std::optional<std::string> {
        auto value = lapilli::process::env_get(env, name);
        if (!value || value->empty()) return std::nullopt;
        return value;
    };
#ifdef _WIN32
    std::string path = get("TEMP").value_or(get("TMP").value_or(
        get("SystemRoot").value_or(get("windir").value_or("")) + "\\temp"));
    if (path.size() > 1 && path.back() == '\\' && path[path.size() - 2] != ':') path.pop_back();
    return path;
#else
    std::string path = get("TMPDIR").value_or(get("TMP").value_or(get("TEMP").value_or("/tmp")));
    if (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
#endif
}

std::string random_suffix() {
    static constexpr char kChars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    const std::string bytes = lapilli::crypto::random_bytes(6);
    std::string suffix;
    for (const unsigned char b : bytes) suffix += kChars[b % 62];
    return suffix;
}

void remove_temp_root(const std::string& root) {
    // rm(root, { recursive, force, maxRetries: 10, retryDelay: 200 })
    for (int attempt = 0; attempt <= 10; ++attempt) {
        std::error_code error;
        stdfs::remove_all(lapilli::fs::from_utf8(root), error);
        if (!error) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

} // namespace

std::string git(const std::string& cwd, const Args& args, int timeout_ms) { return run_git(cwd, args, timeout_ms); }

std::string git_without_lfs(const std::string& cwd, const Args& args, int timeout_ms) {
    return run_git(cwd, args, timeout_ms, kNoLfsFilterArgs);
}

const Args& no_lfs_filter_args() { return kNoLfsFilterArgs; }

void assert_safe_ref(const std::string& value, const std::string& label) {
    static const js::JsRegex pattern(R"(^(?![-/])(?!.*(?:\.\.|@\{|\/\/))[A-Za-z0-9._/-]+(?<!\/)$)");
    if (!pattern.test(value)) throw WorkspaceError(label + " is not a safe Git ref");
}

void assert_safe_sha(const Json& value, const std::string& label) {
    static const js::JsRegex pattern("^[0-9a-fA-F]{7,64}$");
    if (!value.is_string() || !pattern.test(value.get<std::string>())) {
        throw WorkspaceError(label + " is not a Git object name");
    }
}

std::string resolve_scratch_root(const Json& settings) {
    std::string configured;
    if (settings.is_object()) {
        auto found = settings.find("reviewScratchRoot");
        if (found != settings.end() && found->is_string()) configured = js::trim(found->get<std::string>());
    }
    if (configured.empty()) return os_tmpdir();
    if (!node_path::is_absolute(configured)) {
        throw WorkspaceError("Review scratch root must be an absolute path.", std::nullopt, "RevisorError");
    }
    return configured;
}

std::string make_scratch_dir(const std::string& prefix, const Json& settings) {
    const std::string root = resolve_scratch_root(settings);
    stdfs::create_directories(lapilli::fs::from_utf8(root));
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::string candidate = node_path::join({root, prefix + random_suffix()});
        std::error_code error;
        if (stdfs::create_directory(lapilli::fs::from_utf8(candidate), error)) {
#ifndef _WIN32
            stdfs::permissions(lapilli::fs::from_utf8(candidate), stdfs::perms::owner_all, stdfs::perm_options::replace, error);
#endif
            return candidate;
        }
        if (error) throw WorkspaceError("mkdtemp failed: " + error.message());
    }
    throw WorkspaceError("mkdtemp failed: no free name under " + root);
}

std::string tracked_changes(const std::string& worktree_path) {
    return git_with_lfs_fallback(worktree_path, {"status", "--porcelain", "--untracked-files=no", "--ignore-submodules=dirty"});
}

std::optional<std::string> branch_worktree(const std::string& repo_path, const std::string& ref) {
    const std::string branch = "refs/heads/" + ref;
    for (const auto& record : parse_worktree_list(git(repo_path, {"worktree", "list", "--porcelain"}))) {
        auto found = record.find("branch");
        if (found != record.end() && found->second == branch) return record.at("worktree");
    }
    return std::nullopt;
}

bool is_ancestor(const std::string& repo_path, const std::string& ancestor, const std::string& descendant) {
    try {
        git(repo_path, {"merge-base", "--is-ancestor", ancestor, descendant});
        return true;
    } catch (const WorkspaceError& error) {
        if (error.exit_code() == 1) return false;
        throw;
    }
}

Json resolve_review_diff_origin(const std::string& source_repo_path, const std::string& base_repo_path,
                                const std::string& head_ref, const std::string& base_ref) {
    assert_safe_ref(head_ref, "head_ref");
    assert_safe_ref(base_ref, "base_ref");
    if (head_ref == base_ref) throw WorkspaceError("head_ref and base_ref must differ.");
    const std::string head_sha = git(source_repo_path, {"rev-parse", "--verify", "refs/heads/" + head_ref});
    const std::string base_sha = git(base_repo_path, {"rev-parse", "--verify", "refs/heads/" + base_ref});
    if (head_sha == base_sha) throw WorkspaceError("The local PR has no commits to review.");
    assert_head_worktree_clean(source_repo_path, head_ref);
    Json out = Json::object();
    out["headSha"] = head_sha;
    out["baseSha"] = base_sha;
    out["mergeBase"] = git(base_repo_path, {"merge-base", head_sha, base_sha});
    return out;
}

Json inspect_local_pull_request(const std::string& repo_path, const std::string& head_ref, const std::string& base_ref) {
    return resolve_review_diff_origin(repo_path, repo_path, head_ref, base_ref);
}

Worktrees prepare_local_worktrees(const Json& request, const Json& settings) {
    const auto text = [&](const char* key) -> std::optional<std::string> {
        auto found = request.find(key);
        if (found == request.end() || !found->is_string()) return std::nullopt;
        return found->get<std::string>();
    };
    const auto repo_path = text("rootPath");
    if (!repo_path || js::trim(*repo_path).empty()) {
        throw WorkspaceError("A review request must carry the registered repository root path.", std::nullopt, "TypeError");
    }
    const auto review_root = text("reviewRootPath");
    if (!review_root || js::trim(*review_root).empty()) {
        throw WorkspaceError("A review request must carry the merge repository path that defines the diff origin.",
                             std::nullopt, "TypeError");
    }
    const Json inspected = resolve_review_diff_origin(*repo_path, *review_root, text("headRef").value_or(""),
                                                      text("baseRef").value_or(""));
    const std::string head_sha = inspected["headSha"].get<std::string>();
    const std::string expected = text("headSha").value_or("");
    if (!same_sha(head_sha, expected)) {
        throw WorkspaceError("head SHA changed before review (expected " + expected + ", found " + head_sha + ")");
    }
    Worktrees worktrees;
    worktrees.root = make_scratch_dir("revisor-local-pr-", settings);
    worktrees.head = node_path::join({worktrees.root, "head"});
    worktrees.base = node_path::join({worktrees.root, "base"});
    worktrees.merge_base = inspected["mergeBase"].get<std::string>();
    try {
        const auto mode = request.find("reviewCheckout");
        if (mode != request.end() && mode->is_string() && mode->get<std::string>() == "sparse") {
            // Only the changed files and the repository root, the same set for head and base
            // (SPEC-REVIEW-SPARSE-CHECKOUT).
            const std::vector<std::string> keep_paths = sparse_review_paths(*repo_path, worktrees.merge_base, head_sha);
            add_sparse_worktree(*repo_path, worktrees.head, head_sha, keep_paths, kNoLfsFilterArgs);
            add_sparse_worktree(*repo_path, worktrees.base, worktrees.merge_base, keep_paths, kNoLfsFilterArgs);
            worktrees.checkout = "sparse";
            return worktrees;
        }
        git_without_lfs(*repo_path, {"worktree", "add", "--detach", worktrees.head, head_sha});
        git_without_lfs(*repo_path, {"worktree", "add", "--detach", worktrees.base, worktrees.merge_base});
        return worktrees;
    } catch (...) {
        cleanup_worktrees(*repo_path, worktrees);
        throw;
    }
}

void cleanup_worktrees(const std::string& repo_path, const Worktrees& worktrees) {
    for (const std::string& path : {worktrees.head, worktrees.base}) {
        try {
            git(repo_path, {"worktree", "remove", "--force", path});
        } catch (...) {
        }
    }
    try {
        git(repo_path, {"worktree", "prune"});
    } catch (...) {
    }
    try {
        remove_temp_root(worktrees.root);
    } catch (...) {
    }
}

std::string diff_patch_id(const std::string& repo_path, const Json& sha, const Json& base_sha) {
    assert_safe_sha(sha, "sha");
    assert_safe_sha(base_sha, "base sha");
    const std::string merge_base = git(repo_path, {"merge-base", sha.get<std::string>(), base_sha.get<std::string>()});
    ProcessRequest diff_request;
    diff_request.command = "git";
    diff_request.args = {"diff", merge_base + ".." + sha.get<std::string>()};
    diff_request.cwd = repo_path;
    diff_request.timeout = std::chrono::milliseconds(120'000);
    const ProcessResult diff = run_process(diff_request);
    if (!diff.ok) {
        const std::string err = js::trim(diff.stderr_text);
        throw WorkspaceError("git diff failed: " + (err.empty() ? js::trim(diff.stdout_text) : err));
    }
    if (js::trim(diff.stdout_text).empty()) return "";
    ProcessRequest patch_request;
    patch_request.command = "git";
    patch_request.args = {"patch-id", "--stable"};
    patch_request.cwd = repo_path;
    patch_request.stdin_data = diff.stdout_text;
    patch_request.timeout = std::chrono::milliseconds(120'000);
    const ProcessResult result = run_process(patch_request);
    if (!result.ok) {
        const std::string err = js::trim(result.stderr_text);
        throw WorkspaceError("git patch-id failed: " + (err.empty() ? js::trim(result.stdout_text) : err));
    }
    const std::string trimmed = js::trim(result.stdout_text);
    const std::size_t space = trimmed.find_first_of(" \t\r\n");
    const std::string patch_id = trimmed.substr(0, space);
    if (patch_id.empty()) throw WorkspaceError("git patch-id produced no identifier for a non-empty diff.");
    return patch_id;
}

bool revisor_autofix_only(const std::string& repo_path, const Json& expected_sha, const Json& current_sha) {
    assert_safe_sha(expected_sha, "expected sha");
    assert_safe_sha(current_sha, "current sha");
    std::string log;
    try {
        log = git(repo_path, {"log", "--format=%H%n%B%x00",
                              expected_sha.get<std::string>() + ".." + current_sha.get<std::string>()});
    } catch (...) {
        return false;
    }
    std::vector<std::string> records;
    for (const std::string& record : split(log, std::string_view("\0", 1))) {
        if (!js::trim(record).empty()) records.push_back(record);
    }
    if (records.empty()) return false;
    return std::all_of(records.begin(), records.end(), [](const std::string& record) {
        const std::vector<std::string> lines = split_lines(record);
        std::size_t sha_line = 0;
        while (sha_line < lines.size() && js::trim(lines[sha_line]).empty()) ++sha_line;
        // findIndex of -1 (no non-empty line) slices from 0 in Node.
        const std::size_t from = sha_line < lines.size() ? sha_line + 1 : 0;
        std::string body;
        for (std::size_t i = from; i < lines.size(); ++i) {
            if (i > from) body += "\n";
            body += lines[i];
        }
        return has_autofix_trailer(body);
    });
}

std::string advance_local_branch(const std::string& repo_path, const std::string& ref, std::string expected_sha,
                                 const std::string& next_sha) {
    assert_safe_ref(ref, "branch");
    const std::string current = git(repo_path, {"rev-parse", "--verify", "refs/heads/" + ref});
    if (!same_sha(current, expected_sha)) {
        if (!revisor_autofix_only(repo_path, Json(expected_sha), Json(current))) {
            throw WorkspaceError("Local branch '" + ref + "' changed while Revisor was working (external commits were added on top of "
                                 + expected_sha + ").");
        }
        if (same_sha(next_sha, current) || is_ancestor(repo_path, next_sha, current)) return current;
        if (!is_ancestor(repo_path, current, next_sha)) {
            throw WorkspaceError("Local branch '" + ref + "' advanced by Revisor's own autofix to " + current + ", but " + next_sha
                                 + " is not built on it; refusing to drop the autofix commits.");
        }
        expected_sha = current;
    }
    if (same_sha(current, next_sha)) return next_sha;
    const auto checked_out_at = branch_worktree(repo_path, ref);
    if (!checked_out_at) {
        git(repo_path, {"update-ref", "refs/heads/" + ref, next_sha, expected_sha});
        return next_sha;
    }
    if (!tracked_changes(*checked_out_at).empty()) {
        throw WorkspaceError("Cannot advance '" + ref + "'; its worktree is no longer clean.");
    }
    git_with_lfs_fallback(*checked_out_at, {"merge", "--ff-only", next_sha});
    return next_sha;
}

std::string commit_and_advance_autofix(const std::string& cwd, const std::string& repo_path, const Json& request) {
    if (!git(cwd, {"status", "--porcelain"}).empty()) {
        git(cwd, {"add", "--all"});
        if (!js::trim(git(cwd, {"diff", "--cached", "--name-only"})).empty()) {
            git(cwd, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost", "commit", "-m",
                      "fix(pr-review): apply automated review fixes", "-m", kAutofixTrailer});
        }
    }
    const std::string reviewed_head = git(cwd, {"rev-parse", "HEAD"});
    const std::string head_sha = request.value("headSha", std::string());
    if (!same_sha(reviewed_head, head_sha)) {
        advance_local_branch(repo_path, request.value("headRef", std::string()), head_sha, reviewed_head);
    }
    return reviewed_head;
}

std::string read_unified_diff(const std::string& cwd, const std::string& merge_base) {
    return git(cwd, {"diff", "--no-ext-diff", merge_base, "--"});
}

std::vector<std::string> read_changed_paths(const std::string& cwd, const std::string& merge_base) {
    const std::string tracked = git(cwd, {"diff", "--name-only", "-z", "--no-renames", merge_base, "--"});
    const std::string untracked = git(cwd, {"ls-files", "--others", "--exclude-standard", "-z"});
    std::vector<std::string> paths;
    std::set<std::string> seen;
    for (const std::string* output : {&tracked, &untracked}) {
        for (const std::string& path : split(*output, std::string_view("\0", 1))) {
            if (!path.empty() && seen.insert(path).second) paths.push_back(path);
        }
    }
    return paths;
}

std::vector<std::string> parse_gitlink_paths(const std::string& raw_diff) {
    const std::vector<std::string> fields = split(raw_diff, std::string_view("\0", 1));
    std::vector<std::string> paths;
    for (std::size_t index = 0; index + 1 < fields.size(); ++index) {
        if (fields[index].rfind(':', 0) != 0) continue;
        const std::vector<std::string> modes = split(fields[index].substr(1), " ");
        const std::string old_mode = modes.empty() ? "" : modes[0];
        const std::string new_mode = modes.size() > 1 ? modes[1] : "";
        if (old_mode == "160000" || new_mode == "160000") paths.push_back(fields[index + 1]);
        index += 1;
    }
    return paths;
}

std::vector<std::string> read_gitlink_paths(const std::string& cwd, const std::string& merge_base) {
    return parse_gitlink_paths(git(cwd, {"diff", "--raw", "-z", "--no-renames", merge_base, "--"}));
}

Json read_change_profile(const std::string& cwd, const std::string& merge_base) {
    const std::string unified_diff = read_unified_diff(cwd, merge_base);
    const std::vector<std::string> changed_paths = read_changed_paths(cwd, merge_base);
    const std::vector<std::string> gitlink_paths = read_gitlink_paths(cwd, merge_base);
    Json out = Json::object();
    out["unifiedDiff"] = unified_diff;
    out["changedPaths"] = changed_paths;
    out["classification"] = logic::classify_change(changed_paths, unified_diff, gitlink_paths);
    return out;
}

void with_worktree_mutation_lock(const std::string& repository_path, const std::function<void()>& operation) {
    if (repository_path.empty()) {
        throw WorkspaceError("Worktree mutation lock requires a repository path.", std::nullopt, "TypeError");
    }
    if (!operation) throw WorkspaceError("Worktree mutation lock requires an operation.", std::nullopt, "TypeError");
    static std::mutex table_mutex;
    static std::map<std::string, std::weak_ptr<std::mutex>> table;
    std::shared_ptr<std::mutex> lock;
    {
        std::lock_guard guard(table_mutex);
        lock = table[repository_path].lock();
        if (!lock) {
            lock = std::make_shared<std::mutex>();
            table[repository_path] = lock;
        }
    }
    std::lock_guard held(*lock);
    operation();
}

} // namespace revisor::worker
