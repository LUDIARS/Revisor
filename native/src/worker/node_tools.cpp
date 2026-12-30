// Domain: review-gate
#include "worker/node_tools.hpp"

#include "cli/context.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "worker/support.hpp"

#include <iostream>

namespace revisor::worker {

using namespace detail;

std::string node_program() {
    auto configured = lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NODE");
    if (configured && !configured->empty()) return *configured;
    return "node";
}

std::string node_root() {
    auto configured = lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NODE_ROOT");
    if (configured && !configured->empty()) return node_path::resolve({*configured});
    std::string directory = cli::executable_directory();
    while (!directory.empty()) {
        const auto package = read_text(node_path::join({directory, "package.json"}));
        if (package) {
            const auto parsed = try_parse(*package);
            if (parsed && parsed->is_object() && parsed->contains("name") && (*parsed)["name"] == "@ludiars/revisor")
                return directory;
        }
        const std::string parent = node_path::dirname(directory);
        if (parent == directory) break;
        directory = parent;
    }
    return "";
}

std::string resolve_anatomia_cli(const Json& anatomia_folder) {
    if (!anatomia_folder.is_string() || js::trim(anatomia_folder.get<std::string>()).empty())
        throw std::runtime_error("Anatomia folder is not configured");
    const std::string folder = node_path::resolve({anatomia_folder.get<std::string>()});
    const std::string cli_path = node_path::join({folder, "bin", "anatomia.mjs"});
    if (!file_exists(cli_path)) throw std::runtime_error("ENOENT: no such file or directory, access '" + cli_path + "'");
    std::cerr << "[anatomia] anatomiaFolder resolved to " << lapilli::json::stringify(Json(folder)) << "\n";
    return cli_path;
}

} // namespace revisor::worker
