// Domain: service-version
// `revisor version services <service...>`: src/service-version-command.mjs, src/service-version.mjs
// and the service definitions of src/catalog-services.mjs.
#pragma once

#include "cli/context.hpp"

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

/** runServiceVersionCommand; nullopt when `args` is not `version services`. */
std::optional<int> run_service_version_command(const Args& args, const Env& env, const Io& io);

} // namespace revisor::cli
