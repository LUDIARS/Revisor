// Domain: service-bootstrap
#include "cli/context.hpp"

#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <map>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace revisor::cli {
namespace {

#ifdef _WIN32
std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), js::narrow<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), js::narrow<int>(text.size()), out.data(), size);
    return out;
}
#endif

void set_variable(const std::string& name, const std::optional<std::string>& value) {
#ifdef _WIN32
    const std::wstring wide_name = widen(name);
    if (value) {
        SetEnvironmentVariableW(wide_name.c_str(), widen(*value).c_str());
        _wputenv_s(wide_name.c_str(), widen(*value).c_str());
    } else {
        SetEnvironmentVariableW(wide_name.c_str(), nullptr);
        _wputenv_s(wide_name.c_str(), L"");
    }
#else
    if (value) setenv(name.c_str(), value->c_str(), 1);
    else unsetenv(name.c_str());
#endif
}

/** Number.parseInt(text, 10); nullopt for NaN. */
std::optional<double> parse_int(const std::string& text) {
    const std::vector<char32_t> points = js::code_points(text);
    std::size_t i = 0;
    while (i < points.size() && js::is_js_space(points[i])) ++i;
    bool negative = false;
    if (i < points.size() && (points[i] == U'+' || points[i] == U'-')) {
        negative = points[i] == U'-';
        ++i;
    }
    double value = 0;
    bool any = false;
    while (i < points.size() && points[i] >= U'0' && points[i] <= U'9') {
        value = value * 10 + static_cast<double>(points[i] - U'0');
        any = true;
        ++i;
    }
    if (!any) return std::nullopt;
    return negative ? -value : value;
}

bool is_session_hook_slot(const std::optional<std::string>& key, const std::optional<std::string>& value) {
    if (!key || js::to_lower_case(js::trim(*key)) != "core.hookspath") return false;
    return js::to_lower_case(value.value_or("")).find("concordia-session-hooks") != std::string::npos;
}

const char* const kSessionHookKeys[] = {"CONCORDIA_SESSION_HOOK_RUNNER", "CONCORDIA_SESSION_HOOK_CONFIG_INDEX"};

} // namespace

Env Env::current() { return Env(lapilli::process::current_environment()); }

std::optional<std::string> Env::get(std::string_view name) const { return lapilli::process::env_get(list_, name); }

std::optional<std::string> Env::non_empty(std::string_view name) const {
    auto value = get(name);
    if (!value || value->empty()) return std::nullopt;
    return value;
}

std::string Io::read_stdin() const {
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return js::decode_utf8_lossy(bytes);
}

std::optional<std::string> option(const Args& args, std::string_view name) {
    const auto it = std::find(args.begin(), args.end(), name);
    if (it == args.end()) return std::nullopt;
    const auto next = it + 1;
    if (next == args.end() || next->rfind("--", 0) == 0) return std::nullopt;
    return *next;
}

bool has(const Args& args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }

void order_like_js(Json& value) {
    if (value.is_array()) {
        for (Json& item : value) order_like_js(item);
        return;
    }
    if (!value.is_object()) return;
    std::vector<std::pair<std::string, Json>> indexed;
    std::vector<std::pair<std::string, Json>> named;
    for (auto& [key, item] : value.items()) {
        order_like_js(item);
        (js::is_array_index(key) ? indexed : named).emplace_back(key, std::move(item));
    }
    if (indexed.empty()) {
        Json rebuilt = Json::object();
        for (auto& [key, item] : named) rebuilt[key] = std::move(item);
        value = std::move(rebuilt);
        return;
    }
    std::stable_sort(indexed.begin(), indexed.end(),
                     [](const auto& a, const auto& b) { return js::array_index(a.first) < js::array_index(b.first); });
    Json rebuilt = Json::object();
    for (auto& [key, item] : indexed) rebuilt[key] = std::move(item);
    for (auto& [key, item] : named) rebuilt[key] = std::move(item);
    value = std::move(rebuilt);
}

Json parse_js_json(std::string_view text) {
    try {
        Json value = Json::parse(text.begin(), text.end());
        order_like_js(value);
        return value;
    } catch (const Json::parse_error& error) {
        // V8 names the token it stopped at; the position is the part both can give.
        const std::size_t position = error.byte > 0 ? error.byte - 1 : 0;
        throw CliError(position >= text.size() ? std::string("Unexpected end of JSON input")
                                               : "Unexpected token in JSON at position " + std::to_string(position));
    } catch (const Json::exception& error) {
        throw CliError(std::string("Invalid JSON: ") + error.what());
    }
}

std::string read_text_file(const std::string& path) {
    std::error_code code;
    const auto native = lapilli::fs::from_utf8(path);
    if (std::filesystem::is_directory(native, code)) throw CliError("EISDIR: illegal operation on a directory, read");
    const auto result = lapilli::fs::read_file(native, std::size_t{1} << 31);
    if (result.status == lapilli::fs::ReadStatus::ok) return js::decode_utf8_lossy(result.bytes);
    if (result.status == lapilli::fs::ReadStatus::missing) {
        throw CliError("ENOENT: no such file or directory, open '" + path + "'");
    }
    throw CliError("EACCES: permission denied, open '" + path + "'");
}

bool exists(const std::string& path) {
    if (path.empty()) return false;
    std::error_code code;
    return std::filesystem::exists(lapilli::fs::from_utf8(path), code);
}

std::string executable_directory() {
    std::filesystem::path path;
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(size);
    path = std::filesystem::path(buffer);
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    _NSGetExecutablePath(buffer.data(), &size);
    path = std::filesystem::weakly_canonical(std::filesystem::path(buffer.c_str()));
#else
    std::error_code code;
    path = std::filesystem::read_symlink("/proc/self/exe", code);
#endif
    const std::u8string text = path.parent_path().u8string();
    return std::string(text.begin(), text.end());
}

std::optional<lapilli::process::EnvList> strip_session_hook_injection(const lapilli::process::EnvList& env) {
    const auto lookup = [&](const std::string& name) { return lapilli::process::env_get(env, name); };
    const auto raw_count = lookup("GIT_CONFIG_COUNT");
    const std::optional<double> count = parse_int(raw_count.value_or(""));
    bool has_session_keys = false;
    for (const char* key : kSessionHookKeys) has_session_keys = has_session_keys || lookup(key).has_value();
    const auto is_session_key = [](const std::string& name) {
        return std::any_of(std::begin(kSessionHookKeys), std::end(kSessionHookKeys), [&](const char* key) { return name == key; });
    };
    lapilli::process::EnvList cleaned;
    if (!count || *count < 0 || *count > 1024) {
        if (!has_session_keys) return std::nullopt;
        for (const auto& entry : env)
            if (!is_session_key(entry.first)) cleaned.push_back(entry);
        return cleaned;
    }
    const int slots = static_cast<int>(*count);
    std::vector<std::pair<std::optional<std::string>, std::optional<std::string>>> kept;
    int removed = 0;
    for (int slot = 0; slot < slots; ++slot) {
        auto key = lookup("GIT_CONFIG_KEY_" + std::to_string(slot));
        auto value = lookup("GIT_CONFIG_VALUE_" + std::to_string(slot));
        if (is_session_hook_slot(key, value)) ++removed;
        else kept.emplace_back(std::move(key), std::move(value));
    }
    if (removed == 0 && !has_session_keys) return std::nullopt;
    std::map<std::string, bool> dropped;
    for (int slot = 0; slot < slots; ++slot) {
        dropped["GIT_CONFIG_KEY_" + std::to_string(slot)] = true;
        dropped["GIT_CONFIG_VALUE_" + std::to_string(slot)] = true;
    }
    dropped["GIT_CONFIG_COUNT"] = true;
    for (const char* key : kSessionHookKeys) dropped[key] = true;
    for (const auto& entry : env)
        if (!dropped.count(entry.first)) cleaned.push_back(entry);
    for (std::size_t slot = 0; slot < kept.size(); ++slot) {
        if (kept[slot].first) cleaned.emplace_back("GIT_CONFIG_KEY_" + std::to_string(slot), *kept[slot].first);
        if (kept[slot].second) cleaned.emplace_back("GIT_CONFIG_VALUE_" + std::to_string(slot), *kept[slot].second);
    }
    if (!kept.empty()) cleaned.emplace_back("GIT_CONFIG_COUNT", std::to_string(kept.size()));
    return cleaned;
}

bool apply_session_hook_injection_strip() {
    const auto before = lapilli::process::current_environment();
    const auto after = strip_session_hook_injection(before);
    if (!after) return false;
    const auto managed = [](const std::string& name) {
        return name == "GIT_CONFIG_COUNT" || name.rfind("GIT_CONFIG_KEY_", 0) == 0 || name.rfind("GIT_CONFIG_VALUE_", 0) == 0
               || name == "CONCORDIA_SESSION_HOOK_RUNNER" || name == "CONCORDIA_SESSION_HOOK_CONFIG_INDEX";
    };
    for (const auto& [name, value] : before)
        if (managed(name)) set_variable(name, std::nullopt);
    for (const auto& [name, value] : *after)
        if (managed(name)) set_variable(name, value);
    return true;
}

void set_process_env(const std::string& name, const std::optional<std::string>& value) { set_variable(name, value); }

} // namespace revisor::cli
