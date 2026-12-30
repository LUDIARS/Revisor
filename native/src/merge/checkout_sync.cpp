// Domain: local-workspace
#include "merge/checkout_sync.hpp"

#include "cli/file_lock.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "logic/leakage.hpp"
#include "worker/workspace.hpp"

#include <algorithm>

namespace revisor::merge {

namespace {

constexpr std::size_t kMaxDetailLength = 2'000;

std::string normalize_for_compare(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (!value.empty() && value.back() == '/') value.pop_back();
    return js::to_lower_case(value);
}

std::string ascii_lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

Json not_synced(const std::string& reason) {
    Json out = Json::object();
    out["synced"] = false;
    out["reason"] = reason;
    return out;
}

std::string first_lines(const std::string& text, std::size_t limit) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        if (!js::trim(line).empty()) lines.push_back(line);
        start = end + 1;
    }
    std::string head;
    for (std::size_t i = 0; i < lines.size() && i < limit; ++i) head += (i == 0 ? "" : " / ") + lines[i];
    return lines.size() > limit ? head + " (ほか " + std::to_string(lines.size() - limit) + " 件)" : head;
}

Json result(const std::string& state, const std::string& detail, const Json& base_sha) {
    Json out = Json::object();
    out["state"] = state;
    out["detail"] = detail;
    out["baseSha"] = base_sha;
    return out;
}

} // namespace

Json sync_source_checkout(const Json* source_root_path, const Json* merge_root_path, const Json* base_ref) {
    if (!js::truthy(source_root_path) || !js::truthy(merge_root_path) || !js::truthy(base_ref))
        return not_synced("sync inputs are incomplete");
    const std::string source = js::to_string(source_root_path);
    const std::string merge = js::to_string(merge_root_path);
    const std::string base = js::to_string(base_ref);
    if (!node_path::is_absolute(source) || !node_path::is_absolute(merge))
        return not_synced("checkout paths must be absolute");
    // The same folder already is the merge result.
    if (normalize_for_compare(source) == normalize_for_compare(merge))
        return not_synced("the source checkout is the merge checkout");
    try {
        worker::assert_safe_ref(base, "base branch");
        const std::string before = worker::git(source, {"rev-parse", "--verify", "refs/heads/" + base});
        // FETCH_HEAD is shared by every Git operation in a checkout: fetch into a private ref.
        const std::string fetched_ref = "refs/revisor/source-checkout-sync/" + cli::new_random_uuid();
        struct Cleanup {
            const std::string& source;
            const std::string& ref;
            ~Cleanup() {
                try {
                    worker::git(source, {"update-ref", "-d", ref});
                } catch (...) {
                    // A failed fetch may not have created the private ref.
                }
            }
        } cleanup{source, fetched_ref};
        worker::git(source, {"fetch", "--no-tags", "--", merge, "refs/heads/" + base + ":" + fetched_ref});
        const std::string target = worker::git(source, {"rev-parse", "--verify", fetched_ref});
        if (ascii_lower(before) == ascii_lower(target)) return not_synced("already up to date");
        // A checkout ahead of the merge result is not fast-forwarded (an intended separate line).
        if (!worker::is_ancestor(source, before, target))
            return not_synced(base + " has local commits that the merge result does not contain");
        // Only a clean worktree that has the branch checked out is fast-forwarded.
        worker::advance_local_branch(source, base, before, target);
        Json out = Json::object();
        out["synced"] = true;
        out["from"] = before;
        out["to"] = target;
        return out;
    } catch (const std::exception& error) {
        return not_synced(error.what());
    }
}

std::string describe_checkout_sync(const std::string& state) {
    if (state == "in_sync") return "登録 checkout の base にマージが入っている";
    if (state == "worktree_dirty")
        return "登録 checkout に追跡ファイルの変更が残っていて base を進められない"
               " (マージが触っていないファイルでも拒否される)";
    if (state == "not_fast_forward") return "マージコミットが登録 checkout の base の子孫でないため fast-forward できない";
    if (state == "missing_commit") return "マージコミットが登録 checkout に無い";
    return "判定できなかった";
}

std::string sanitize_checkout_sync_detail(const std::string& text) {
    static const js::JsRegex kPrivateEndpoint(
        "\\bhttps?:\\/\\/(?:localhost|127(?:\\.\\d{1,3}){3}|10(?:\\.\\d{1,3}){3}|192\\.168(?:\\.\\d{1,3}){2}|172\\.(?:1[6-9]|2\\d|3[01])(?:\\.\\d{1,3}){2}|\\[::1\\]|[^\\s/:]+\\.local)(?::\\d+)?(?=\\/|\\s|$)(?:\\/[^\\s]*)?",
        "gi");
    static const js::JsRegex kAbsolutePath(
        "(?:(?<![A-Za-z0-9])[A-Za-z]:[\\\\/]|(?:^|(?<=[\\s\"'(=]))\\/)(?:[^\\s\"'(),;]*[\\\\/])+([^\\s\"'(),;]*)", "g");
    static const js::JsRegex kSpaces("\\s+", "g");
    std::string redacted = logic::redact_secret_lines(text);
    redacted = js::replace(kPrivateEndpoint, redacted, [](const js::RegexMatch&) { return std::string("[redacted: private endpoint]"); });
    redacted = js::replace(kAbsolutePath, redacted,
                           [](const js::RegexMatch& match) { return "…/" + match.groups[1].value_or(""); });
    redacted = js::trim(js::replace(kSpaces, redacted, [](const js::RegexMatch&) { return std::string(" "); }));
    const std::wstring units = js::to_units(redacted);
    if (units.size() <= kMaxDetailLength) return redacted;
    return js::from_units(std::wstring_view(units).substr(0, kMaxDetailLength)) + "[truncated]";
}

Json inspect_checkout_sync(const std::string& repo_path, const std::string& base_ref, const Json& merge_commit_sha) {
    worker::assert_safe_ref(base_ref, "base_ref");
    worker::assert_safe_sha(merge_commit_sha, "merge commit sha");
    const std::string merge_sha = merge_commit_sha.get<std::string>();

    std::string base_sha;
    try {
        base_sha = js::trim(worker::git(repo_path, {"rev-parse", "refs/heads/" + base_ref}));
        worker::assert_safe_sha(Json(base_sha), "base branch sha");
    } catch (const std::exception& error) {
        // Without the base branch there is nothing to judge; that is not the merge's failure.
        return result("unknown", sanitize_checkout_sync_detail(error.what()), Json(nullptr));
    }
    // The common path first: the merge is in the base.
    try {
        if (worker::is_ancestor(repo_path, merge_sha, base_sha)) return result("in_sync", "", base_sha);
    } catch (const std::exception& error) {
        return result("unknown", sanitize_checkout_sync_detail(error.what()), base_sha);
    }
    // A missing commit (publication) differs from one that is present but not on the base (checkout).
    try {
        worker::git(repo_path, {"cat-file", "-e", merge_sha + "^{commit}"});
    } catch (const worker::WorkspaceError& error) {
        // A process that could not run or timed out did not establish absence.
        if (!error.exit_code()) return result("unknown", sanitize_checkout_sync_detail(error.what()), base_sha);
        return result("missing_commit", describe_checkout_sync("missing_commit"), base_sha);
    } catch (const std::exception&) {
        return result("missing_commit", describe_checkout_sync("missing_commit"), base_sha);
    }
    // advanceLocalBranch refuses a dirty worktree before trying a fast-forward: judge in that order.
    try {
        const auto worktree_path = worker::branch_worktree(repo_path, base_ref);
        if (worktree_path) {
            const std::string changes = worker::tracked_changes(*worktree_path);
            if (!changes.empty()) {
                return result("worktree_dirty",
                              sanitize_checkout_sync_detail(describe_checkout_sync("worktree_dirty") + ": "
                                                            + first_lines(changes, 5)),
                              base_sha);
            }
        }
    } catch (const std::exception& error) {
        return result("unknown", sanitize_checkout_sync_detail(error.what()), base_sha);
    }
    return result("not_fast_forward", describe_checkout_sync("not_fast_forward"), base_sha);
}

} // namespace revisor::merge
