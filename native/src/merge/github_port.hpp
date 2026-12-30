// Domain: remote-publication
// The GitHub side of the merge path, as replaceable functions (Node passes createClient and
// runRemoteGit the same way). The defaults are the CLI's GitHubAppClient and runAuthenticatedGit.
#pragma once

#include "cli/context.hpp"
#include "lapilli/json.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace revisor::merge {

using lapilli::Json;

/** What the merge path asks of a GitHubAppClient. */
class GitHubClient {
public:
    virtual ~GitHubClient() = default;
    virtual std::string installation_token(const std::string& repository) = 0;
    /** The release, or null when GitHub answers 404. */
    virtual Json release_by_tag(const std::string& repository, const std::string& tag) = 0;
    virtual Json create_release(const std::string& repository, const Json& release) = 0;
};

/** createClient(readGitHubAppCredentials(env)). */
using CreateGitHubClient = std::function<std::shared_ptr<GitHubClient>(const cli::Env& env)>;
/** runAuthenticatedGit({ cwd, args, token, env, authorizedPublication }): trimmed stdout. */
using RemoteGit = std::function<std::string(const std::string& cwd, const std::vector<std::string>& args,
                                            const std::string& token, const cli::Env& env, bool authorized_publication)>;

/** Reads the App credentials from the config and wraps cli::GitHubAppClient. */
CreateGitHubClient default_create_github_client();
/** cli::run_authenticated_git with `env` as the child's environment. */
RemoteGit default_remote_git();

} // namespace revisor::merge
