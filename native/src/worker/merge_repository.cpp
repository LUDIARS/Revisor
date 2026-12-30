// Domain: local-workspace
#include "worker/merge_repository.hpp"

#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "worker/workspace.hpp"

#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <set>
#include <thread>

namespace revisor::worker {

namespace stdfs = std::filesystem;

namespace {

constexpr const char* kMergeRepositoriesDirectory = "merge-repositories";
constexpr const char* kSourceRemote = "revisor-source";

std::string portable_absolute_path(const std::string& path) {
    std::string out = node_path::resolve({path});
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::vector<std::string> source_git_args(const std::vector<std::string>& source_directories,
                                         const std::vector<std::string>& args) {
    std::vector<std::string> out;
    for (const std::string& path : source_directories) {
        out.push_back("-c");
        out.push_back("safe.directory=" + path);
    }
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

std::vector<std::string> registered_source_directories(const std::string& root_path, const MergeGit& run_git) {
    const std::string source_path = portable_absolute_path(root_path);
    // Resolving the git directory already opens the registered repository, so it needs the same
    // trust the clone does: the registered root and the conventional `<root>/.git`.
    const std::vector<std::string> discovery = {source_path, source_path + "/.git"};
    const std::string git_directory = portable_absolute_path(
        run_git(root_path, source_git_args(discovery, {"rev-parse", "--absolute-git-dir"}), 120'000));
    std::vector<std::string> out = {source_path};
    if (git_directory != source_path) out.push_back(git_directory);
    return out;
}

std::string text_of(const Json& value, std::string_view key) {
    const Json* found = js::get(&value, key);
    return js::nullish(found) ? std::string() : js::to_string(found);
}

std::string repository_directory_name(const Json& repository) {
    const std::string lower = js::to_lower_case(text_of(repository, "repository"));
    std::string slug;
    bool dash = false;
    for (const char c : lower) {
        const auto u = static_cast<unsigned char>(c);
        const bool keep = (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || c == '.' || c == '_' || c == '-';
        if (keep) {
            slug += c;
            dash = false;
        } else if (!dash) {
            slug += '-';
            dash = true;
        }
    }
    const auto first = slug.find_first_not_of('-');
    const auto last = slug.find_last_not_of('-');
    slug = first == std::string::npos ? std::string() : slug.substr(first, last - first + 1);
    if (slug.empty()) slug = "repository";
    return slug + "-" + lapilli::crypto::sha256_hex(lower).substr(0, 12);
}

bool path_exists(const std::string& path) {
    std::error_code error;
    return stdfs::exists(lapilli::fs::from_utf8(path), error);
}

bool lexists(const std::string& path) {
    std::error_code error;
    const auto status = stdfs::symlink_status(lapilli::fs::from_utf8(path), error);
    if (error) {
        if (error == std::errc::no_such_file_or_directory) return false;
        throw stdfs::filesystem_error("lstat", lapilli::fs::from_utf8(path), error);
    }
    return status.type() != stdfs::file_type::not_found;
}

/** rm(path, { recursive, force, maxRetries: 10, retryDelay: 200 }). */
void remove_tree(const stdfs::path& path) {
    for (int attempt = 0; attempt <= 10; ++attempt) {
        std::error_code error;
        stdfs::remove_all(path, error);
        if (!error) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

stdfs::path make_temp_directory(const std::string& parent, const std::string& prefix) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const stdfs::path candidate =
            lapilli::fs::from_utf8(node_path::join({parent, prefix + lapilli::crypto::random_hex(3)}));
        std::error_code error;
        if (stdfs::create_directory(candidate, error)) return candidate;
    }
    throw std::runtime_error("EEXIST: could not create a temporary directory in '" + parent + "'");
}

std::string path_text(const stdfs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

void initialize_merge_repository(const std::string& repositories_root, const std::string& merge_root,
                                 const Json& repository, const std::string& base_ref,
                                 const std::vector<std::string>& source_directories, const MergeGit& run_git) {
    const stdfs::path staging_root = make_temp_directory(repositories_root, ".initialize-");
    const std::string staged = path_text(staging_root / "repository");
    struct Cleanup {
        stdfs::path path;
        ~Cleanup() { remove_tree(path); }
    } cleanup{staging_root};
    // A local clone hard-links immutable objects but keeps refs, index and worktree independent.
    // Not --shared: its alternates file would tie this repository to the registered checkout.
    run_git(repositories_root,
            source_git_args(source_directories, {"clone", "--no-checkout", "--origin", kSourceRemote, "--",
                                                 text_of(repository, "rootPath"), staged}),
            300'000);
    std::string base_sha;
    try {
        base_sha = run_git(staged, {"rev-parse", "--verify", "refs/heads/" + base_ref}, 120'000);
    } catch (...) {
        run_git(staged,
                source_git_args(source_directories, {"fetch", "--no-tags", kSourceRemote,
                                                     "+refs/heads/" + base_ref + ":refs/heads/" + base_ref}),
                120'000);
        base_sha = run_git(staged, {"rev-parse", "--verify", "refs/heads/" + base_ref}, 120'000);
    }
    // No branch checked out: branch movement can use update-ref CAS.
    run_git(staged, {"checkout", "--detach", base_sha}, 120'000);
    run_git(staged, {"config", "revisor.repository", text_of(repository, "repository")}, 120'000);
    stdfs::rename(lapilli::fs::from_utf8(staged), lapilli::fs::from_utf8(merge_root));
}

void assert_merge_repository_identity(const std::string& merge_root, const Json& repository, const MergeGit& run_git) {
    const std::string inside = run_git(merge_root, {"rev-parse", "--is-inside-work-tree"}, 120'000);
    if (inside != "true") throw std::runtime_error("Revisor merge repository is invalid: " + merge_root);
    const std::string identity = run_git(merge_root, {"config", "--get", "revisor.repository"}, 120'000);
    if (js::to_lower_case(identity) != js::to_lower_case(text_of(repository, "repository")))
        throw std::runtime_error("Revisor merge repository identity mismatch at '" + merge_root + "'.");
}

bool is_ancestor_or_false(const MergeGit& run_git, const std::string& root, const std::string& ancestor,
                          const std::string& descendant) {
    try {
        run_git(root, {"merge-base", "--is-ancestor", ancestor, descendant}, 120'000);
        return true;
    } catch (...) {
        // Any failure, not only "not an ancestor", keeps the base where it is.
        return false;
    }
}

std::string preparation_lock_path(const Json& repository, const std::string& state_path) {
    const std::string repositories_root = resolve_merge_repositories_root(state_path);
    return node_path::join({repositories_root, repository_directory_name(repository) + ".prepare"});
}

void delete_ref_quietly(const MergeGit& run_git, const std::string& root, const std::string& ref) {
    try {
        run_git(root, {"update-ref", "-d", ref}, 120'000);
    } catch (...) {
    }
}

std::string ascii_lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

} // namespace

MergeGit default_merge_git() {
    return [](const std::string& cwd, const std::vector<std::string>& args, int timeout_ms) {
        return git(cwd, args, timeout_ms);
    };
}

std::string resolve_merge_repositories_root(const std::string& state_path) {
    if (js::trim(state_path).empty())
        js::throw_type_error("The Revisor state path is required for merge preparation.");
    const std::optional<std::string> value = cli::Env::current().get(cli::config::kMergeRepositoriesRootEnv);
    const std::string configured = value ? js::trim(*value) : std::string();
    if (configured.empty())
        return node_path::join({node_path::dirname(node_path::resolve({state_path})), kMergeRepositoriesDirectory});
    if (!node_path::is_absolute(configured))
        js::throw_type_error(std::string(cli::config::kMergeRepositoriesRootEnv) + " must be an absolute path.");
    return node_path::resolve({configured});
}

std::string resolve_merge_repository_path(const Json& repository, const Json* state_path) {
    if (state_path == nullptr || !state_path->is_string() || js::trim(state_path->get<std::string>()).empty())
        js::throw_type_error("The Revisor state path is required for merge preparation.");
    return node_path::join(
        {resolve_merge_repositories_root(state_path->get<std::string>()), repository_directory_name(repository)});
}

Json catch_up_merge_base_from_source(const std::string& merge_root, const std::string& source_root,
                                     const std::string& base_ref, const std::vector<std::string>& source_directories,
                                     const MergeGit& run_git) {
    assert_safe_ref(base_ref, "base_ref");
    const std::string ref = "refs/heads/" + base_ref;
    const std::string staging_ref = "refs/revisor/source-base/" + base_ref;
    struct Cleanup {
        const MergeGit& run_git;
        const std::string& root;
        const std::string& ref;
        ~Cleanup() { delete_ref_quietly(run_git, root, ref); }
    } cleanup{run_git, merge_root, staging_ref};
    run_git(merge_root,
            source_git_args(source_directories, {"fetch", "--no-tags", "--force", portable_absolute_path(source_root),
                                                 "+" + ref + ":" + staging_ref}),
            300'000);
    const std::string source_base = run_git(merge_root, {"rev-parse", "--verify", staging_ref}, 120'000);
    const std::string merge_base = run_git(merge_root, {"rev-parse", "--verify", ref}, 120'000);
    Json out = Json::object();
    if (ascii_lower(merge_base) == ascii_lower(source_base)) {
        out["status"] = "already";
        out["mergeBaseSha"] = merge_base;
        out["sourceBaseSha"] = source_base;
        return out;
    }
    if (is_ancestor_or_false(run_git, merge_root, merge_base, source_base)) {
        run_git(merge_root, {"update-ref", ref, source_base, merge_base}, 120'000);
        out["status"] = "advanced";
        out["mergeBaseSha"] = source_base;
        out["sourceBaseSha"] = source_base;
        return out;
    }
    out["status"] = is_ancestor_or_false(run_git, merge_root, source_base, merge_base) ? "source_behind" : "diverged";
    out["mergeBaseSha"] = merge_base;
    out["sourceBaseSha"] = source_base;
    return out;
}

Json prepare_merge_repository(const Json& repository, const Json& pull_request, const std::string& state_path,
                              const MergeGit& run_git) {
    if (!js::truthy(js::get(&repository, "repository")) || !js::truthy(js::get(&repository, "rootPath")))
        js::throw_type_error("A registered repository is required for merge preparation.");
    if (!js::truthy(js::get(&pull_request, "headRef")) || !js::truthy(js::get(&pull_request, "baseRef")))
        js::throw_type_error("A local PR with head and base refs is required for merge preparation.");
    const std::string head_ref = text_of(pull_request, "headRef");
    const std::string base_ref = text_of(pull_request, "baseRef");
    assert_safe_ref(head_ref, "head_ref");
    assert_safe_ref(base_ref, "base_ref");

    const std::string repositories_root = resolve_merge_repositories_root(state_path);
    const Json state_json(state_path);
    const std::string merge_root = resolve_merge_repository_path(repository, &state_json);
    stdfs::create_directories(lapilli::fs::from_utf8(repositories_root));
    const std::string root_path = text_of(repository, "rootPath");
    Json result;
    // Review admission prepares this repository too: serialize the whole prepare across processes.
    cli::with_file_lock(
        preparation_lock_path(repository, state_path),
        [&] {
            const std::vector<std::string> source_directories = registered_source_directories(root_path, run_git);
            if (!path_exists(merge_root)) {
                initialize_merge_repository(repositories_root, merge_root, repository, base_ref, source_directories,
                                            run_git);
            }
            assert_merge_repository_identity(merge_root, repository, run_git);
            // A registration may move to another checkout: the clone follows the registration.
            run_git(merge_root, {"remote", "set-url", kSourceRemote, node_path::resolve({root_path})}, 120'000);
            run_git(merge_root,
                    source_git_args(source_directories, {"fetch", "--no-tags", "--force", kSourceRemote,
                                                         "+refs/heads/" + head_ref + ":refs/heads/" + head_ref}),
                    300'000);
            // The merge base must not fall behind the registered checkout (fast-forward only).
            catch_up_merge_base_from_source(merge_root, root_path, base_ref, source_directories, run_git);
            result = js::spread_copy(repository);
            result["registeredRootPath"] = root_path;
            result["rootPath"] = merge_root;
        },
        "merge-repository-prepare", std::chrono::milliseconds(300'000));
    return result;
}

Json read_base_divergence(const Json& repository, const std::string& base_ref, const MergeGit& run_git) {
    const Json* registered = js::get(&repository, "registeredRootPath");
    if (!js::truthy(registered) || !js::truthy(js::get(&repository, "rootPath"))) return Json(nullptr);
    try {
        assert_safe_ref(base_ref, "base_ref");
        const std::string ref = "refs/heads/" + base_ref;
        const std::string root = text_of(repository, "rootPath");
        const std::string merge_base = run_git(root, {"rev-parse", "--verify", ref}, 120'000);
        const std::string registered_base = run_git(js::to_string(registered), {"rev-parse", "--verify", ref}, 120'000);
        Json out = Json::object();
        if (merge_base == registered_base) {
            out["diverged"] = false;
        } else {
            out["diverged"] = !is_ancestor_or_false(run_git, root, registered_base, merge_base)
                              && !is_ancestor_or_false(run_git, root, merge_base, registered_base);
        }
        out["mergeBaseSha"] = merge_base;
        out["registeredBaseSha"] = registered_base;
        return out;
    } catch (...) {
        // A diagnostic read never fails the merge path.
        return Json(nullptr);
    }
}

Json advance_merge_base_after_bootstrap(const Json& repository, const std::string& state_path,
                                        const std::string& base_ref, const std::string& parent_sha,
                                        const std::string& bootstrap_sha, const MergeGit& run_git) {
    if (!js::truthy(js::get(&repository, "repository")) || !js::truthy(js::get(&repository, "rootPath")))
        js::throw_type_error("A registered repository is required to advance the merge base.");
    assert_safe_ref(base_ref, "base_ref");
    const Json state_json(state_path);
    const std::string merge_root = resolve_merge_repository_path(repository, &state_json);
    Json out = Json::object();
    // A repository never merged has no clone yet; it will be cloned with the bootstrap commit.
    if (!path_exists(merge_root)) {
        out["status"] = "no-merge-repository";
        return out;
    }
    cli::with_file_lock(
        preparation_lock_path(repository, state_path),
        [&] {
            const std::string ref = "refs/heads/" + base_ref;
            const std::string merge_base = run_git(merge_root, {"rev-parse", "--verify", ref}, 120'000);
            if (merge_base == bootstrap_sha) {
                out["status"] = "already";
                out["mergeBaseSha"] = merge_base;
                return;
            }
            if (merge_base != parent_sha) {
                out["status"] = "not-in-step";
                out["mergeBaseSha"] = merge_base;
                return;
            }
            const std::vector<std::string> source_directories =
                registered_source_directories(text_of(repository, "rootPath"), run_git);
            const std::string staging_ref = "refs/revisor-bootstrap/" + base_ref;
            struct Cleanup {
                const MergeGit& run_git;
                const std::string& root;
                const std::string& ref;
                ~Cleanup() { delete_ref_quietly(run_git, root, ref); }
            } cleanup{run_git, merge_root, staging_ref};
            run_git(merge_root,
                    source_git_args(source_directories,
                                    {"fetch", "--no-tags", "--force",
                                     portable_absolute_path(text_of(repository, "rootPath")),
                                     "+" + ref + ":" + staging_ref}),
                    300'000);
            const std::string fetched = run_git(merge_root, {"rev-parse", "--verify", staging_ref}, 120'000);
            if (fetched != bootstrap_sha) {
                // The checkout moved again right after the bootstrap: leave the base alone.
                out["status"] = "not-in-step";
                out["mergeBaseSha"] = merge_base;
                return;
            }
            run_git(merge_root, {"update-ref", ref, bootstrap_sha, parent_sha}, 120'000);
            out["status"] = "advanced";
            out["mergeBaseSha"] = bootstrap_sha;
        },
        "merge-repository-bootstrap", std::chrono::milliseconds(300'000));
    return out;
}

bool recover_merge_index_lock(const Json& repository, const IndexLockRecovery& options) {
    if (!options.windows || !js::truthy(js::get(&repository, "registeredRootPath"))) return false;
    const std::string cwd = node_path::resolve({text_of(repository, "rootPath")});
    if (js::to_lower_case(cwd) == js::to_lower_case(node_path::resolve({text_of(repository, "registeredRootPath")})))
        return false;
    // The persistent merge repository is an independent clone with its own .git.
    const std::string index_lock = node_path::join({cwd, ".git", "index.lock"});
    if (!lexists(index_lock)) return false;
    std::optional<std::string> local;
    for (const auto& entry : options.env)
        if (ascii_lower(entry.first) == "localappdata") local = entry.second;
    if (!local || local->empty() || !node_path::is_absolute(*local))
        throw std::runtime_error("Structor lock clear requires an absolute LOCALAPPDATA path.");
    static const std::set<std::string> kStructorEnv = {"localappdata", "path", "systemroot", "temp", "tmp", "windir"};
    std::vector<std::pair<std::string, std::string>> env;
    for (const auto& entry : options.env)
        if (kStructorEnv.count(ascii_lower(entry.first))) env.push_back(entry);
    const Json result = options.execute(node_path::join({*local, "Structor", "bin", "structor.exe"}),
                                        {"--json", "lock", "clear", cwd}, cwd, env);
    Json response;
    try {
        response = Json::parse(text_of(result, "stdout"));
    } catch (...) {
        const std::string stderr_text = js::trim(text_of(result, "stderr"));
        throw std::runtime_error("Structor lock clear did not return JSON: "
                                 + (stderr_text.empty() ? std::string("missing or invalid response") : stderr_text));
    }
    const Json* outcome = js::get(&response, "result");
    if (!js::truthy(js::get(&result, "ok")) || !(js::get(&response, "ok") != nullptr && js::get(&response, "ok")->is_boolean() && js::get(&response, "ok")->get<bool>())
        || !js::equals(js::get(&response, "operation"), "lock clear") || !js::is_array(js::get(outcome, "removed"))) {
        const Json* error = js::get(&response, "error");
        const Json* code = js::get(error, "code");
        std::string reason = "unexpected lock clear response";
        if (js::truthy(code)) {
            const Json* message = js::get(error, "message");
            reason = js::trim(js::to_string(code) + ": " + (js::nullish(message) ? std::string() : js::to_string(message)));
        }
        throw std::runtime_error("Structor lock clear failed: " + reason);
    }
    if (lexists(index_lock))
        throw std::runtime_error("Structor lock clear returned successfully, but index.lock is still present.");
    return true;
}

} // namespace revisor::worker
