// Domain: service-version
// `revisor version services <service...>`: src/service-version-command.mjs, src/service-version.mjs
// and the service definitions of src/catalog-services.mjs.
#pragma once

#include "cli/context.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace revisor::cli {

struct ServiceDefinition {
    std::optional<std::string> code;
    std::optional<std::string> name;
    std::optional<int> port;
    std::optional<std::string> cwd;
    std::optional<std::string> repo;
    std::optional<std::string> project_code;
    std::optional<std::string> health_url;
};

/** parseServiceDefinitions(catalogText, workspaceRoot). */
std::vector<ServiceDefinition> parse_service_definitions(const std::string& catalog_text, const std::string& workspace_root);
/** listServiceDefinitions(cwd). */
std::vector<ServiceDefinition> list_service_definitions(const std::string& cwd);
/** findServiceDefinitions(definitions, identifier). */
std::vector<ServiceDefinition> find_service_definitions(const std::vector<ServiceDefinition>& definitions, const std::string& identifier);

/** releaseService.releaseState(repository); may throw (the version file then answers alone). */
using ReleaseStateReader = std::function<Json(const std::string& repository)>;

/**
 * collectServiceVersions(selectors, { cwd, repositories, releaseState }): one { requested, found, services }
 * per selector, in order. Each selector may hold several names separated by commas. CliError when none is
 * named. The health probes run in parallel; `release_state` is called from the calling thread only and
 * may be empty (no release state: the version file answers).
 */
Json collect_service_versions(const std::vector<std::string>& selectors, const std::string& cwd, const Json& repositories,
                              const ReleaseStateReader& release_state);

/** runServiceVersionCommand; nullopt when `args` is not `version services`. */
std::optional<int> run_service_version_command(const Args& args, const Env& env, const Io& io);

} // namespace revisor::cli
