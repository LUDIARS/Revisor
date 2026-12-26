// Domain: review-gate
#include "logic/host_identifiers.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"

#include <algorithm>
#include <array>

namespace revisor::logic {
namespace {

using lapilli::Json;

// The patterns are copied from src/host-identifiers.mjs (String.raw sources and literals).
constexpr const char* kPathSegment = R"([^\\/\s"'\x60<>|*?:;,()\[\]]*)";

const js::JsRegex& ipv4() {
    static const js::JsRegex re(R"((?<![\w.])(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?!\w|\.\d|\/\d))", "g");
    return re;
}

const js::JsRegex& drive_path() {
    static const js::JsRegex re(std::string(R"((?<![A-Za-z0-9_])[A-Za-z]:(?:\\{1,2}|/)+()") + kPathSegment +
                                    R"()(?:(?:\\{1,2}|/)+()" + kPathSegment + "))?",
                                "g");
    return re;
}

const js::JsRegex& posix_home() {
    static const js::JsRegex re(R"((?<![\w.~\-/])\/(Users|home)\/([^/\s"'`<>]*)\/)", "g");
    return re;
}

const js::JsRegex& full_drive_path() {
    static const js::JsRegex re(std::string(R"((?<![A-Za-z0-9_])[A-Za-z]:(?:(?:\\{1,2}|/)+)") + kPathSegment + ")*", "g");
    return re;
}

const js::JsRegex& full_home_path() {
    static const js::JsRegex re(R"((?<![\w.~\-/])\/(?:Users|home)\/[^/\s"'`<>]*(?:\/[^/\s"'`<>|*?:;,()\[\]]*)*)", "g");
    return re;
}

bool is_private_host_address(const std::array<int, 4>& octets) {
    for (int octet : octets)
        if (octet > 255) return false;
    const int a = octets[0], b = octets[1], d = octets[3];
    if (d == 0 || d == 255) return false;
    if (a == 10) return true;
    if (a == 172) return b >= 16 && b <= 31;
    if (a == 192) return b == 168;
    if (a == 100) return b >= 64 && b <= 127;
    if (a == 169) return b == 254;
    return false;
}

bool is_placeholder_segment(std::string_view segment) {
    if (segment.empty()) return true;
    const char c = segment.front();
    return c == '<' || c == '$' || c == '%' || c == '{';
}

bool has_concrete_drive_path(std::string_view line) {
    for (const auto& match : drive_path().match_all(line)) {
        const std::string first = match.groups[1].value_or("");
        if (is_placeholder_segment(first)) continue;
        if (js::to_lower_case(first) == "users" && is_placeholder_segment(match.groups[2].value_or(""))) continue;
        return true;
    }
    return false;
}

bool has_concrete_home_path(std::string_view line) {
    for (const auto& match : posix_home().match_all(line))
        if (!is_placeholder_segment(match.groups[2].value_or(""))) return true;
    return false;
}

std::string normalize_path_for_root(std::string_view path) {
    std::string out;
    out.reserve(path.size());
    for (char c : path) {
        const char mapped = c == '\\' ? '/' : c;
        if (mapped == '/' && !out.empty() && out.back() == '/') continue;
        out += mapped;
    }
    if (!out.empty() && out.back() == '/') out.pop_back();
    return js::to_lower_case(out);
}

bool is_under_root(std::string_view path, const std::vector<std::string>& roots) {
    const std::string normalized = normalize_path_for_root(path);
    return std::any_of(roots.begin(), roots.end(), [&](const std::string& root) {
        return normalized == root || normalized.rfind(root + "/", 0) == 0;
    });
}

[[noreturn]] void fail(const std::string& message) { throw js::ThrownError("Error", message); }

} // namespace

bool contains_private_ip(std::string_view line) {
    if (js::utf16_length(line) < 7) return false;
    for (const auto& match : ipv4().match_all(line)) {
        std::array<int, 4> octets{};
        for (std::size_t k = 0; k < 4; ++k) octets[k] = js::parse_integer<int>(*match.groups[k + 1]).value_or(0);
        if (is_private_host_address(octets)) return true;
    }
    return false;
}

bool contains_local_path(std::string_view line) {
    if (js::utf16_length(line) < 3) return false;
    return has_concrete_drive_path(line) || has_concrete_home_path(line);
}

bool contains_builtin(std::string_view kind, std::string_view line) {
    if (kind == "private-ip") return contains_private_ip(line);
    if (kind == "local-path") return contains_local_path(line);
    return false;
}

Json normalize_category_modes(const Json& raw, bool undefined) {
    Json modes = Json::object();
    for (const auto& kind : kBuiltinDetectorKinds) modes[kind] = kDefaultCategoryMode;
    for (const auto& kind : kKeywordCategoryKinds) modes[kind] = kDefaultCategoryMode;
    if (undefined) return modes;
    if (!raw.is_object()) fail("Confidential term categories must be an object.");
    for (const std::string& kind : js::own_keys(raw)) {
        // `kind in modes` also sees Object.prototype's names.
        if (!modes.contains(kind) && !js::is_object_prototype_key(kind))
            fail("Confidential term categories lists an unknown category.");
        const Json& value = raw[kind];
        std::string mode;
        bool is_string = false;
        if (value.is_string()) {
            mode = value.get<std::string>();
            is_string = true;
        } else if (value.is_object() && value.contains("mode") && value["mode"].is_string()) {
            mode = value["mode"].get<std::string>();
            is_string = true;
        }
        if (!is_string || std::find(kCategoryModes.begin(), kCategoryModes.end(), mode) == kCategoryModes.end())
            fail("Confidential term category mode must be advisory, enforce, or off.");
        if (kind != "__proto__") modes[kind] = mode;
    }
    return modes;
}

std::vector<std::string> normalize_workspace_roots(const Json& raw, bool undefined) {
    if (undefined) return {};
    if (!raw.is_array()) fail("Confidential term workspaceRoots must be an array.");
    static const js::JsRegex drive_root(R"(^[a-z]:\/[^/])");
    static const js::JsRegex posix_root(R"(^\/[^/]+\/[^/])");
    std::vector<std::string> roots;
    for (const Json& value : raw) {
        const std::string root = value.is_string() ? normalize_path_for_root(js::trim(value.get<std::string>())) : std::string();
        if (!drive_root.test(root) && !posix_root.test(root)) fail("Confidential term workspaceRoots lists an invalid root.");
        roots.push_back(root);
    }
    return roots;
}

bool local_paths_all_under_roots(std::string_view line, const std::vector<std::string>& roots) {
    if (roots.empty()) return false;
    int concrete = 0;
    for (const auto& match : full_drive_path().match_all(line)) {
        const std::string& path = *match.groups[0];
        if (!has_concrete_drive_path(path)) continue;
        if (!is_under_root(path, roots)) return false;
        ++concrete;
    }
    for (const auto& match : full_home_path().match_all(line)) {
        const std::string& path = *match.groups[0];
        if (!has_concrete_home_path(path + "/")) continue;
        if (!is_under_root(path, roots)) return false;
        ++concrete;
    }
    return concrete > 0;
}

std::vector<std::string> enabled_builtin_detector_kinds(const Json& category_modes) {
    std::vector<std::string> kinds;
    for (const auto& kind : kBuiltinDetectorKinds) {
        const bool off = category_modes.is_object() && category_modes.contains(kind) && category_modes[kind] == "off";
        if (!off) kinds.push_back(kind);
    }
    return kinds;
}

} // namespace revisor::logic
