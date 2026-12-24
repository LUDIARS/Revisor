// Domain: local-workspace
#include "worker/review_checkout.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "worker/process.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <stdexcept>

namespace revisor::worker {

namespace {

/** gitText: stdout as it is (no trim), `git <first non-dash arg> failed: ...` otherwise. */
std::string git_text(const std::string& cwd, const std::vector<std::string>& args,
                     const std::vector<std::string>& config_args, const std::string& stdin_data = "",
                     int timeout_ms = 120'000) {
    ProcessRequest request;
    request.command = "git";
    request.args = config_args;
    request.args.insert(request.args.end(), args.begin(), args.end());
    request.cwd = cwd;
    request.stdin_data = stdin_data;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    const ProcessResult result = run_process(request);
    if (!result.ok) {
        std::string name;
        for (const std::string& arg : args) {
            if (arg.rfind("-", 0) != 0) {
                name = arg;
                break;
            }
        }
        const std::string err = js::trim(result.stderr_text);
        throw WorkspaceError("git " + name + " failed: " + (err.empty() ? js::trim(result.stdout_text) : err));
    }
    return result.stdout_text;
}

std::vector<std::string> nul_list(const std::string& output) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= output.size()) {
        const std::size_t end = output.find('\0', start);
        const std::string item = output.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!item.empty()) out.push_back(item);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

/** /^\d+ blob [0-9a-f]+\t(.+)$/s on one ls-tree entry. */
std::optional<std::string> root_blob_path(const std::string& entry) {
    std::size_t i = 0;
    while (i < entry.size() && std::isdigit(static_cast<unsigned char>(entry[i]))) ++i;
    if (i == 0 || entry.compare(i, 6, " blob ") != 0) return std::nullopt;
    i += 6;
    const std::size_t hex_start = i;
    while (i < entry.size() && ((entry[i] >= '0' && entry[i] <= '9') || (entry[i] >= 'a' && entry[i] <= 'f'))) ++i;
    if (i == hex_start || i >= entry.size() || entry[i] != '\t') return std::nullopt;
    std::string path = entry.substr(i + 1);
    if (path.empty()) return std::nullopt;
    return path;
}

std::string nul_join(const std::vector<std::string>& paths) {
    std::string out;
    for (const std::string& path : paths) {
        out += path;
        out.push_back('\0');
    }
    return out;
}

} // namespace

std::optional<std::string> validate_review_checkout(const Json* value) {
    if (value == nullptr || value->is_null()) return std::nullopt;
    if (value->is_string()) {
        const std::string mode = value->get<std::string>();
        if (mode == "full" || mode == "sparse") return mode;
    }
    throw std::runtime_error("review_checkout must be one of full, sparse.");
}

std::string review_checkout_mode(const Json& repository) {
    if (repository.is_object()) {
        const auto found = repository.find("reviewCheckout");
        if (found != repository.end() && found->is_string() && found->get<std::string>() == "sparse") return "sparse";
    }
    return "full";
}

std::vector<std::string> sparse_review_paths(const std::string& repo_path, const std::string& merge_base,
                                             const std::string& head_sha) {
    const std::vector<std::string> changed =
        nul_list(git_text(repo_path, {"diff", "--name-only", "--no-renames", "-z", merge_base, head_sha, "--"}, {}));
    std::vector<std::string> paths = changed;
    for (const std::string& entry : nul_list(git_text(repo_path, {"ls-tree", "-z", head_sha}, {}))) {
        if (auto path = root_blob_path(entry)) paths.push_back(*path);
    }
    // [...new Set(paths)].sort(): UTF-16 code unit order.
    std::vector<std::string> unique;
    std::set<std::string> seen;
    for (const std::string& path : paths)
        if (seen.insert(path).second) unique.push_back(path);
    std::stable_sort(unique.begin(), unique.end(), [](const std::string& left, const std::string& right) {
        return js::to_units(left) < js::to_units(right);
    });
    return unique;
}

void add_sparse_worktree(const std::string& repo_path, const std::string& worktree_path, const std::string& sha,
                         const std::vector<std::string>& keep_paths, const std::vector<std::string>& config_args) {
    git_text(repo_path, {"worktree", "add", "--no-checkout", "--detach", worktree_path, sha}, config_args);
    git_text(worktree_path, {"read-tree", sha}, config_args);
    const std::set<std::string> keep(keep_paths.begin(), keep_paths.end());
    const std::vector<std::string> indexed = nul_list(git_text(worktree_path, {"ls-files", "-z"}, config_args));
    std::vector<std::string> skipped;
    std::vector<std::string> present;
    for (const std::string& path : indexed) (keep.count(path) ? present : skipped).push_back(path);
    if (!skipped.empty()) {
        git_text(worktree_path, {"update-index", "-z", "--skip-worktree", "--stdin"}, config_args, nul_join(skipped));
    }
    if (!present.empty()) {
        git_text(worktree_path, {"checkout-index", "-z", "-f", "--stdin"}, config_args, nul_join(present), 600'000);
    }
}

} // namespace revisor::worker
