// The Revisor service port from Excubitor (src/catalog.mjs): the injected <CODE>_PORT, or the
// service block in Excubitor/catalog/services.yaml or a repository's excubitor.catalog.yaml.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace revisor::cli::catalog {

/** findWorkspaceRoot(cwd). Throws CliError. */
std::string find_workspace_root(const std::string& cwd);
/** readServicePort(text, code). Throws CliError. */
int read_service_port(std::string_view catalog_text, std::string_view service_code);
/** readInjectedServicePort(env, code). Throws CliError on an invalid value. */
std::optional<int> read_injected_service_port(const Env& env, std::string_view service_code);
/** resolveServicePort(cwd, code). */
int resolve_service_port(const std::string& cwd, std::string_view service_code);
/** resolveManagedServicePort(cwd, env, code). */
int resolve_managed_service_port(const std::string& cwd, const Env& env, std::string_view service_code = "revisor");

} // namespace revisor::cli::catalog
