// The GitHub side of the CLI's pushes: src/authenticated-git.mjs (the canonical HTTPS remote and git
// with the installation token as an extra header), src/github-app.mjs (the App JWT and the
// installation token), src/github-reachability.mjs and assertGitHubPublishRemoteUrl of
// src/plain-git-publication.mjs.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::cli {

/** The RevisorError GitHubAppClient throws for an unexpected status (with error.status / error.apiPath). */
class GitHubApiError : public CliError {
public:
    GitHubApiError(const std::string& message, int status, std::string api_path)
        : CliError(message), status_(status), api_path_(std::move(api_path)) {}
    [[nodiscard]] int status() const noexcept { return status_; }
    [[nodiscard]] const std::string& api_path() const noexcept { return api_path_; }

private:
    int status_;
    std::string api_path_;
};

/** githubRemoteUrl(repository). */
std::string github_remote_url(const Json* repository);

/** createAppJwt({ appId, privateKey, now }) with `now_ms` the clock in milliseconds. */
std::string create_app_jwt(const std::string& app_id, const std::string& private_key, long long now_ms);

struct GitHubAccess {
    bool reachable = false;
    std::string token;
    std::string reason;
};

/** resolveGitHubAccess({ repository, env }): the installation token, or unreachable when the App is not installed. */
GitHubAccess resolve_github_access(const Json& repository, const Env& env);

/**
 * runAuthenticatedGit({ cwd, args, token, env, authorizedPublication }): `env` is this process's
 * environment plus `overlay` and without `remove`.
 */
std::string run_authenticated_git(const std::string& cwd, const Args& args, const std::string& token,
                                  const lapilli::process::EnvList& overlay, const std::vector<std::string>& remove,
                                  bool authorized_publication);

/** assertGitHubPublishRemoteUrl(remoteUrl, repository): the trimmed URL, or CliError. */
std::string assert_github_publish_remote_url(const std::string& remote_url, const std::string& repository);

/** Date.now(). */
long long now_millis();
/** new Date(ms).toISOString(). */
std::string iso_time(long long ms);

} // namespace revisor::cli
