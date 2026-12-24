// Domain: service-bootstrap
#include "cli/catalog.hpp"

#include "common/js_regex.hpp"
#include "common/node_path.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>
#include <system_error>

#include "lapilli/fs.hpp"

namespace revisor::cli::catalog {
namespace {

std::string catalog_dir() { return node_path::join({"Excubitor", "catalog"}); }


std::optional<int> port_from_fragments(const std::string& root, std::string_view code) {
    const auto names = directory_names(root);
    if (!names) return std::nullopt;
    for (const std::string& name : *names) {
        const std::string fragment = node_path::join({root, name, "excubitor.catalog.yaml"});
        if (!exists(fragment)) continue;
        try {
            return read_service_port(read_text_file(fragment), code);
        } catch (const std::exception&) {
            // This fragment does not declare the service.
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<std::vector<std::string>> directory_names(const std::string& root) {
    std::error_code error;
    std::filesystem::directory_iterator it(lapilli::fs::from_utf8(root), error);
    if (error) return std::nullopt;
    // readdirSync lists in alphasort order (libuv's scandir); a Dirent of a link is not a directory.
    std::vector<std::string> names;
    for (const auto& entry : it) {
        std::error_code type_error;
        if (!std::filesystem::is_directory(entry.symlink_status(type_error))) continue;
        const std::u8string name = entry.path().filename().u8string();
        names.emplace_back(name.begin(), name.end());
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::optional<std::string> central_catalog(const std::string& cwd) {
    const std::string candidate = node_path::join({find_workspace_root(cwd), catalog_dir(), "services.yaml"});
    return exists(candidate) ? std::optional<std::string>(candidate) : std::nullopt;
}

std::string find_workspace_root(const std::string& cwd) {
    std::string current = node_path::resolve({cwd});
    while (true) {
        if (exists(node_path::join({current, catalog_dir()}))) return current;
        const std::string parent = node_path::dirname(current);
        if (parent == current) break;
        current = parent;
    }
    throw CliError("Excubitor catalog directory was not found above the current directory.");
}

int read_service_port(std::string_view text, std::string_view code) {
    static const js::JsRegex split("(?=^  - code:)", "m");
    static const js::JsRegex code_line("^  - code:\\s*(\\S+)\\s*$", "m");
    static const js::JsRegex port_line("^    port:\\s*(\\d+)\\s*$", "m");
    // String#split at each lookahead match after the start; positions are UTF-16 units.
    const std::wstring units = js::to_units(text);
    std::vector<std::string> blocks;
    std::size_t last = 0;
    for (const auto& match : split.match_all(text)) {
        if (match.index == 0 || match.index == last) continue;
        blocks.push_back(js::from_units(units.substr(last, match.index - last)));
        last = match.index;
    }
    blocks.push_back(js::from_units(units.substr(last)));
    for (const std::string& block : blocks) {
        const auto found = code_line.exec(block);
        if (!found || !found->groups[1] || *found->groups[1] != code) continue;
        const auto port = port_line.exec(block);
        double value = -1;
        if (port && port->groups[1]) {
            try {
                value = std::stod(*port->groups[1]);
            } catch (const std::exception&) {
                value = -1;
            }
        }
        if (value < 1 || value > 65535) {
            throw CliError("Service '" + std::string(code) + "' has no valid catalog port.");
        }
        return static_cast<int>(value);
    }
    throw CliError("Service '" + std::string(code) + "' is not registered in Excubitor.");
}

std::optional<int> read_injected_service_port(const Env& env, std::string_view code) {
    std::string key;
    for (const char c : code) {
        const char upper = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
        key += ((upper >= 'A' && upper <= 'Z') || (upper >= '0' && upper <= '9')) ? upper : '_';
    }
    key += "_PORT";
    const auto raw = env.get(key);
    if (!raw) return std::nullopt;
    static const js::JsRegex pattern("^[1-9]\\d*$");
    if (!pattern.test(*raw) || raw->size() > 5 || std::stoi(*raw) > 65535) {
        throw CliError("Excubitor injected an invalid " + key + ".");
    }
    return std::stoi(*raw);
}

int resolve_service_port(const std::string& cwd, std::string_view code) {
    const std::string root = find_workspace_root(cwd);
    const auto central = central_catalog(cwd);
    std::optional<std::string> central_error;
    if (central) {
        try {
            return read_service_port(read_text_file(*central), code);
        } catch (const CliError& error) {
            central_error = error.what();
        }
    }
    if (auto port = port_from_fragments(root, code)) return *port;
    throw CliError(central_error.value_or("Service '" + std::string(code) + "' is not registered in Excubitor."));
}

int resolve_managed_service_port(const std::string& cwd, const Env& env, std::string_view code) {
    if (auto port = read_injected_service_port(env, code)) return *port;
    return resolve_service_port(cwd, code);
}

} // namespace revisor::cli::catalog
