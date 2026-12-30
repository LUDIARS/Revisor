// Domain: remote-publication
#include "merge/base_relanding.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/node_path.hpp"
#include "merge/merge_errors.hpp"
#include "worker/review_checkout.hpp"
#include "worker/workspace.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <filesystem>
#include <set>

namespace revisor::merge {

namespace {

constexpr std::size_t kMaxReportedPaths = 20;
constexpr std::size_t kMaxReportedPathLength = 240;

std::string shown_path(const std::string& path) {
    const std::wstring units = js::to_units(path);
    if (units.size() <= kMaxReportedPathLength) return path;
    return js::from_units(std::wstring_view(units).substr(0, kMaxReportedPathLength - 3)) + "...";
}

std::string make_temp_directory(const std::string& prefix) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::string candidate = prefix + lapilli::crypto::random_hex(3);
        std::error_code error;
        if (std::filesystem::create_directory(lapilli::fs::from_utf8(candidate), error)) return candidate;
    }
    throw std::runtime_error("EEXIST: could not create a temporary directory '" + prefix + "XXXXXX'");
}

} // namespace

std::vector<std::string> conflicted_paths(const std::string& worktree_path) {
    std::string output;
    try {
        output = worker::git(worktree_path, {"ls-files", "--unmerged", "-z"});
    } catch (...) {
        // An unreadable index gives nothing to judge by: not a conflict.
        return {};
    }
    std::vector<std::string> paths;
    std::set<std::string> seen;
    std::size_t start = 0;
    while (start <= output.size()) {
        std::size_t end = output.find('\0', start);
        if (end == std::string::npos) end = output.size();
        const std::string record = output.substr(start, end - start);
        start = end + 1;
        if (record.empty()) continue;
        const auto separator = record.find('\t');
        if (separator == std::string::npos) continue;
        const std::string path = record.substr(separator + 1);
        // One path appears up to three times (stages 1, 2 and 3).
        if (!path.empty() && seen.insert(path).second) paths.push_back(path);
    }
    return paths;
}

std::string conflict_message(const std::string& base_ref, const std::vector<std::string>& paths) {
    if (paths.empty())
        return "The head conflicts with the current '" + base_ref + "'; Revisor does not resolve conflicts automatically.";
    std::string listed;
    const std::size_t shown = std::min(paths.size(), kMaxReportedPaths);
    for (std::size_t i = 0; i < shown; ++i)
        listed += (i == 0 ? "" : ", ") + lapilli::json::stringify(Json(shown_path(paths[i])));
    const std::size_t remaining = paths.size() - shown;
    return "The head conflicts with the current '" + base_ref + "' in " + std::to_string(paths.size()) + " file(s): " + listed
           + (remaining > 0 ? ", and " + std::to_string(remaining) + " more" : "")
           + ". Resolve them and submit a new review; Revisor does not resolve conflicts automatically.";
}

Json reland_head_on_base(const std::string& repo_path, const std::string& worktree_path, const Json& base_sha,
                         const Json& head_sha, const std::string& base_ref, const std::string& checkout) {
    // Both values become Git revisions; persisted state reaches this boundary too.
    worker::assert_safe_sha(base_sha, "base_sha");
    worker::assert_safe_sha(head_sha, "head_sha");
    const std::string base = base_sha.get<std::string>();
    const std::string head = head_sha.get<std::string>();
    if (checkout == "sparse") {
        const std::string merge_base = worker::git(repo_path, {"merge-base", base, head});
        const std::vector<std::string> keep_paths = worker::sparse_review_paths(repo_path, merge_base, head);
        worker::add_sparse_worktree(repo_path, worktree_path, base, keep_paths, worker::no_lfs_filter_args());
    } else {
        worker::git_without_lfs(repo_path, {"worktree", "add", "--detach", worktree_path, base});
    }
    try {
        // A squash merge stages a single-parent result; Git asks for an identity even with --no-commit.
        worker::git_without_lfs(worktree_path, {"-c", "user.name=LUDIARS Revisor", "-c", "user.email=revisor@localhost",
                                                "merge", "--squash", "--no-commit", head});
    } catch (const std::exception& error) {
        std::vector<std::string> paths = conflicted_paths(worktree_path);
        static const js::JsRegex kConflict("CONFLICT|Automatic merge failed", "i");
        if (!paths.empty() || kConflict.test(error.what())) {
            const std::string message = conflict_message(base_ref, paths);
            throw MergeConflictError(message, std::move(paths));
        }
        throw;
    }
    Json out = Json::object();
    out["worktreePath"] = worktree_path;
    out["baseSha"] = base;
    out["headSha"] = head;
    return out;
}

Json probe_base_mergeability(const Json& merge_repository, const std::string& base_ref, const Json& head_sha) {
    worker::assert_safe_ref(base_ref, "base_ref");
    worker::assert_safe_sha(head_sha, "head sha");
    const std::string root_path = js::to_string(js::get(&merge_repository, "rootPath"));
    const std::string root = make_temp_directory(node_path::join({root_path, ".probe-"}));
    const std::string worktree_path = node_path::join({root, "probe"});
    Json out = Json::object();
    try {
        const std::string base_sha = worker::git(root_path, {"rev-parse", "--verify", "refs/heads/" + base_ref});
        reland_head_on_base(root_path, worktree_path, Json(base_sha), head_sha, base_ref,
                            worker::review_checkout_mode(merge_repository));
        out["status"] = "clean";
        out["baseSha"] = base_sha;
        out["conflictedPaths"] = Json::array();
    } catch (const MergeConflictError& error) {
        out["status"] = "conflict";
        out["conflictedPaths"] = Json::array();
        for (const auto& path : error.conflicted_paths()) out["conflictedPaths"].push_back(path);
        out["reason"] = error.what();
    } catch (const std::exception& error) {
        out = Json::object();
        out["status"] = "unknown";
        out["conflictedPaths"] = Json::array();
        out["reason"] = error.what();
    }
    worker::Worktrees worktrees;
    worktrees.root = root;
    worktrees.head = worktree_path;
    worktrees.base = node_path::join({root, "unused"});
    worker::cleanup_worktrees(root_path, worktrees);
    return out;
}

} // namespace revisor::merge
