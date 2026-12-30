// Domain: remote-publication
#include "merge/github_port.hpp"

#include "cli/config_store.hpp"
#include "cli/github_access.hpp"

namespace revisor::merge {

namespace {

class AppClient final : public GitHubClient {
public:
    explicit AppClient(cli::config::GitHubAppCredentials credentials) : client_(std::move(credentials)) {}
    std::string installation_token(const std::string& repository) override { return client_.installation_token(repository); }
    Json release_by_tag(const std::string& repository, const std::string& tag) override {
        return client_.release_by_tag(repository, tag);
    }
    Json create_release(const std::string& repository, const Json& release) override {
        return client_.create_release(repository, release);
    }

private:
    cli::GitHubAppClient client_;
};

} // namespace

CreateGitHubClient default_create_github_client() {
    return [](const cli::Env& env) -> std::shared_ptr<GitHubClient> {
        return std::make_shared<AppClient>(cli::config::read_github_app_credentials(env));
    };
}

RemoteGit default_remote_git() {
    return [](const std::string& cwd, const std::vector<std::string>& args, const std::string& token, const cli::Env& env,
              bool authorized_publication) {
        // The overlay is the whole environment of the call; names it lacks are removed.
        std::vector<std::string> remove;
        const cli::Env process_env = cli::Env::current();
        for (const auto& [name, value] : process_env.list()) {
            bool kept = false;
            for (const auto& entry : env.list()) kept = kept || entry.first == name;
            if (!kept) remove.push_back(name);
        }
        return cli::run_authenticated_git(cwd, args, token, env.list(), remove, authorized_publication);
    };
}

} // namespace revisor::merge
