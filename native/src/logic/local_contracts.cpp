// Domain: local-pr-lifecycle
#include "logic/local_contracts.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <set>
#include <vector>

namespace revisor::logic {
namespace {

using lapilli::Json;

constexpr double kMaxAugurBlockTimeoutMs = 4 * 60 * 60'000;
const std::vector<std::string_view> kChangeKinds = {"code", "docs", "test", "config", "infra", "asset", "generated"};
const std::vector<std::string_view> kNotifyEvents = {"release", "merged"};

[[noreturn]] void fail(const std::string& message) { throw js::ThrownError("Error", message); }

std::string number_text(double value) { return js::number_to_string(value); }

bool is_integer(const Json* value) {
    if (!js::is_number(value)) return false;
    const double n = value->get<double>();
    return std::isfinite(n) && std::floor(n) == n;
}

bool is_ascii_word(char c, std::string_view extra) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || extra.find(c) != std::string_view::npos;
}

bool is_digits(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// /^[A-Za-z0-9_.-]+\/[A-Za-z0-9_.-]+$/
bool is_repository_name(std::string_view text) {
    const auto slash = text.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == text.size()) return false;
    for (std::size_t i = 0; i < text.size(); ++i)
        if (i != slash && !is_ascii_word(text[i], "_.-")) return false;
    return true;
}

// /^(?!\/)(?!.*(?:\.\.|@\{|\/\/))[A-Za-z0-9._/-]+(?<!\/)$/
bool is_safe_ref(std::string_view ref) {
    if (ref.empty() || ref.front() == '/' || ref.back() == '/') return false;
    if (ref.find("..") != std::string_view::npos || ref.find("//") != std::string_view::npos) return false;
    return std::all_of(ref.begin(), ref.end(), [](char c) { return is_ascii_word(c, "._/-"); });
}

// /^[^\0\r\n"&|<>^%!]*$/
bool is_safe_command_part(std::string_view text) {
    return text.find_first_of(std::string_view("\0\r\n\"&|<>^%!", 11)) == std::string_view::npos;
}

// /[぀-ヿ㐀-鿿豈-﫿]/
bool has_japanese(std::string_view utf8) {
    for (const char32_t cp : js::code_points(utf8))
        if ((cp >= 0x3040 && cp <= 0x30ff) || (cp >= 0x3400 && cp <= 0x9fff) || (cp >= 0xf900 && cp <= 0xfaff)) return true;
    return false;
}

bool is_sensitive_url_parameter(std::string_view key) {
    std::string lower(key);
    for (char& c : lower)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    static const std::set<std::string, std::less<>> names = {
        "token", "access_token", "accesstoken", "key", "api_key", "apikey", "auth", "authorization",
        "credential", "password", "secret", "sig", "signature"};
    return names.count(lower) > 0;
}

bool is_sha(const Json* value) {
    if (!js::is_string(value)) return false;
    const auto& text = value->get_ref<const std::string&>();
    return text.size() == 40 && std::all_of(text.begin(), text.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
           });
}

// Returns a pointer: GCC's -Wdangling-reference misreads a returned reference here.
const Json* object(const Json* value, const std::string& label) {
    if (!js::truthy(value) || !value->is_object()) fail(label + " must be an object.");
    return value;
}

std::string text(const Json* value, const std::string& label, double maximum = 255) {
    if (!js::is_string(value)) fail(label + " is invalid.");
    const auto& raw = value->get_ref<const std::string&>();
    std::string trimmed = js::trim(raw);
    if (trimmed.empty() || static_cast<double>(js::utf16_length(raw)) > maximum) fail(label + " is invalid.");
    return trimmed;
}

Json nullable_string(const Json* value, const std::string& label, double maximum = std::numeric_limits<double>::infinity()) {
    if (value && value->is_null()) return nullptr;
    if (!js::is_string(value) || static_cast<double>(js::utf16_length(value->get_ref<const std::string&>())) > maximum)
        fail(label + " is invalid.");
    return *value;
}

Json non_negative_integer(const Json* value, const std::string& label) {
    if (!is_integer(value) || value->get<double>() < 0) fail(label + " must be a non-negative integer.");
    return *value;
}

std::string git_ref(const Json* value, const std::string& label) {
    std::string ref = text(value, label);
    if (!is_safe_ref(ref)) fail(label + " is not a safe Git ref.");
    return ref;
}

Json string_list(const Json* value, const std::string& label) {
    if (value == nullptr) return Json::array();
    bool bad = !js::is_array(value) || value->size() > 50;
    if (!bad) {
        for (const Json& item : *value) {
            if (!item.is_string() || js::trim(item.get_ref<const std::string&>()).empty()
                || js::utf16_length(item.get_ref<const std::string&>()) > 100) {
                bad = true;
                break;
            }
        }
    }
    if (bad) fail(label + " is invalid.");
    Json out = Json::array();
    std::set<std::string> seen;
    for (const Json& item : *value) {
        std::string trimmed = js::trim(item.get_ref<const std::string&>());
        if (seen.insert(trimmed).second) out.push_back(std::move(trimmed));
    }
    return out;
}

std::string japanese_text(const Json* value, const std::string& label, double maximum = 255) {
    std::string normalized = text(value, label, maximum);
    if (!has_japanese(normalized)) fail(label + " must be written in Japanese.");
    return normalized;
}

// The number of leading '#' when a JS white space follows them, else 0.
std::size_t heading_level(std::string_view line) {
    std::size_t count = 0;
    while (count < line.size() && line[count] == '#') ++count;
    if (count == 0 || count == line.size()) return 0;
    const auto rest = js::code_points(line.substr(count));
    return !rest.empty() && js::is_js_space(rest.front()) ? count : 0;
}

std::string section_content(std::string_view markdown, std::string_view heading) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (true) {
        const auto end = markdown.find('\n', start);
        std::string_view line = markdown.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (end != std::string_view::npos && !line.empty() && line.back() == '\r') line.remove_suffix(1);
        lines.emplace_back(js::trim(line));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    // /^##\s+<heading>\s*$/ on the trimmed line.
    const auto is_heading = [&](const std::string& line) {
        if (line.rfind("##", 0) != 0) return false;
        const auto rest = js::code_points(std::string_view(line).substr(2));
        std::size_t i = 0;
        while (i < rest.size() && js::is_js_space(rest[i])) ++i;
        if (i == 0) return false;
        const auto wanted = js::code_points(heading);
        return std::equal(rest.begin() + static_cast<std::ptrdiff_t>(i), rest.end(), wanted.begin(), wanted.end());
    };
    const auto first = std::find_if(lines.begin(), lines.end(), is_heading);
    if (first == lines.end()) return "";
    auto last = lines.end();
    for (auto it = first + 1; it != lines.end(); ++it) {
        const std::size_t level = heading_level(*it);
        if (level >= 1 && level <= 2) {
            last = it;
            break;
        }
    }
    std::string joined;
    bool any = false;
    for (auto it = first + 1; it != last; ++it) {
        const std::size_t level = heading_level(*it);
        if (level >= 1 && level <= 6) continue;
        if (any) joined += '\n';
        any = true;
        joined += *it;
    }
    return js::trim(joined);
}

std::string pr_content(const Json* value) {
    std::string body = text(value, "PR content", 65'536);
    for (const char* heading : {"実装内容", "受け入れ条件"}) {
        const std::string content = section_content(body, heading);
        if (content.empty()) fail(std::string("PR content requires a non-empty '## ") + heading + "' section.");
        if (!has_japanese(content)) fail(std::string("PR content section '## ") + heading + "' must be written in Japanese.");
    }
    return body;
}

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// /^\/channels\/(?:@me|\d+)\/\d+\/\d+$/
bool is_discord_message_path(std::string_view path) {
    constexpr std::string_view prefix = "/channels/";
    if (path.rfind(prefix, 0) != 0) return false;
    path.remove_prefix(prefix.size());
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (true) {
        const auto slash = path.find('/', start);
        parts.push_back(path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start));
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return parts.size() == 3 && (parts[0] == "@me" || is_digits(parts[0])) && is_digits(parts[1]) && is_digits(parts[2]);
}

// /^\/archives\/[A-Z0-9]+\/p\d+$/
bool is_slack_message_path(std::string_view path) {
    constexpr std::string_view prefix = "/archives/";
    if (path.rfind(prefix, 0) != 0) return false;
    path.remove_prefix(prefix.size());
    const auto slash = path.find('/');
    if (slash == std::string_view::npos || slash == 0) return false;
    const auto channel = path.substr(0, slash);
    if (!std::all_of(channel.begin(), channel.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }))
        return false;
    const auto message = path.substr(slash + 1);
    return message.size() >= 2 && message.front() == 'p' && is_digits(message.substr(1));
}

Json source_link(const Json& value, std::size_t index) {
    const std::string at = "source_links[" + std::to_string(index) + "]";
    object(&value, at);
    const std::string platform = text(js::get(&value, "platform"), at + ".platform", 20);
    if (platform != "discord" && platform != "slack") fail(at + ".platform is invalid.");
    const std::string label = text(js::get(&value, "label"), at + ".label", 100);
    const std::string url = text(js::get(&value, "url"), at + ".url", 2'048);
    const auto parsed = lapilli::url::parse(url);
    if (!parsed) fail(at + ".url is invalid.");
    if (!parsed->username.empty() || !parsed->password.empty()) fail(at + ".url must not contain credentials.");
    bool sensitive = false;
    for (const auto& [key, unused] : lapilli::url::parse_query(parsed->search))
        if (is_sensitive_url_parameter(key)) sensitive = true;
    // URL#hash is "" for an empty fragment as well as for none.
    if (parsed->hash.size() > 1 || sensitive) fail(at + ".url must not contain credentials.");
    const std::string& host = parsed->hostname;
    const bool is_source_message = platform == "discord"
                                       ? host == "discord.com" && is_discord_message_path(parsed->pathname)
                                       : ends_with(host, ".slack.com") && is_slack_message_path(parsed->pathname);
    if (parsed->protocol != "https:" || !is_source_message) fail(at + ".url does not identify a source message.");
    // Lapilli's href drops an empty fragment, which URL#toString keeps as a bare '#'. A '#' always
    // starts the fragment of a special URL, and only https URLs get this far.
    std::string href = parsed->href();
    if (parsed->hash.empty() && url.find('#') != std::string::npos) href += '#';
    return Json{{"platform", platform}, {"label", label}, {"url", std::move(href)}};
}

Json source_links(const Json* value) {
    if (value == nullptr) return Json::array();
    if (!js::is_array(value) || value->size() > 8) fail("source_links is invalid.");
    std::vector<Json> links;
    for (std::size_t i = 0; i < value->size(); ++i) links.push_back(source_link((*value)[i], i));
    Json out = Json::array();
    std::set<std::string> seen;
    for (Json& link : links)
        if (seen.insert(link["url"].get<std::string>()).second) out.push_back(std::move(link));
    return out;
}

// node:path's isAbsolute and `relative(".", resolve(".", cwd)).startsWith("..")` for the platform
// Revisor runs on: posix on Linux and macOS, win32 on Windows.
#ifdef _WIN32
bool is_separator(char c) { return c == '/' || c == '\\'; }
bool has_drive(std::string_view path) {
    return path.size() >= 2 && path[1] == ':' && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'));
}
bool path_is_absolute(std::string_view path) {
    if (!path.empty() && is_separator(path[0])) return true;
    return has_drive(path) && path.size() >= 3 && is_separator(path[2]);
}
char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
#else
bool is_separator(char c) { return c == '/'; }
bool path_is_absolute(std::string_view path) { return !path.empty() && path[0] == '/'; }
#endif

bool leaves_repository(std::string_view cwd) {
#ifdef _WIN32
    if (has_drive(cwd)) {
        // A drive-relative path on another drive resolves there, and path.relative returns it whole.
        const std::string here = std::filesystem::current_path().string();
        if (!has_drive(here) || lower_ascii(here[0]) != lower_ascii(cwd[0])) return false;
        cwd.remove_prefix(2);
    }
#endif
    std::vector<std::string_view> stack;
    std::size_t start = 0;
    while (start <= cwd.size()) {
        std::size_t end = start;
        while (end < cwd.size() && !is_separator(cwd[end])) ++end;
        const auto part = cwd.substr(start, end - start);
        if (part == "..") {
            if (stack.empty()) return true;
            stack.pop_back();
        } else if (!part.empty() && part != ".") {
            stack.push_back(part);
        }
        start = end + 1;
    }
    return !stack.empty() && stack.front().rfind("..", 0) == 0;
}

Json change_kind_list(const Json* value, std::size_t index) {
    bool bad = !js::is_array(value) || value->empty() || value->size() > kChangeKinds.size();
    if (!bad) {
        for (const Json& kind : *value) {
            if (!kind.is_string()
                || std::find(kChangeKinds.begin(), kChangeKinds.end(), kind.get_ref<const std::string&>()) == kChangeKinds.end()) {
                bad = true;
                break;
            }
        }
    }
    if (bad) {
        std::string list;
        for (std::size_t i = 0; i < kChangeKinds.size(); ++i) list += (i ? ", " : "") + std::string(kChangeKinds[i]);
        fail("test_cases[" + std::to_string(index) + "].kinds must be a non-empty subset of " + list + ".");
    }
    Json out = Json::array();
    for (const Json& kind : *value)
        if (!js::includes(out, &kind)) out.push_back(kind);
    return out;
}

Json test_case(const Json& value, std::size_t index) {
    const std::string at = "test_cases[" + std::to_string(index) + "]";
    object(&value, at);
    const std::string name = text(js::get(&value, "name"), at + ".name", 100);
    const std::string command = text(js::get(&value, "command"), at + ".command", 260);
    static const Json no_args = Json::array();
    const Json* args = js::coalesce(js::get(&value, "args"), &no_args);
    bool bad_args = !args->is_array() || args->size() > 64;
    if (!bad_args) {
        for (const Json& argument : *args) {
            if (!argument.is_string() || js::utf16_length(argument.get_ref<const std::string&>()) > 1'000
                || !is_safe_command_part(argument.get_ref<const std::string&>())) {
                bad_args = true;
                break;
            }
        }
    }
    if (bad_args) fail(at + ".args is invalid.");
    if (!is_safe_command_part(command)) fail(at + ".command contains shell metacharacters.");
    const Json* cwd_value = js::get(&value, "cwd");
    const std::string cwd = cwd_value == nullptr ? std::string(".") : text(cwd_value, at + ".cwd");
    if (path_is_absolute(cwd) || leaves_repository(cwd)) fail(at + ".cwd must stay inside the repository.");
    const Json* timeout_value = js::get(&value, "timeout_ms");
    const double timeout_ms = timeout_value == nullptr ? 10 * 60'000 : js::to_number(timeout_value);
    if (!std::isfinite(timeout_ms) || std::floor(timeout_ms) != timeout_ms || timeout_ms < 1'000 || timeout_ms > 60 * 60'000)
        fail(at + ".timeout_ms is invalid.");
    // testCaseCoverage, then testCaseNeedsDatabase.
    const Json* kinds_value = js::get(&value, "kinds");
    Json kinds = js::nullish(kinds_value) ? Json(nullptr) : change_kind_list(kinds_value, index);
    const Json* runtime = js::get(&value, "runtime");
    if (runtime != nullptr && !runtime->is_boolean()) fail(at + ".runtime must be a boolean.");
    const Json* always = js::get(&value, "always");
    if (always != nullptr && !always->is_boolean()) fail(at + ".always must be a boolean.");
    const Json* database = js::get(&value, "database");
    if (database != nullptr && !database->is_boolean()) fail(at + ".database must be a boolean.");
    Json out = Json::object();
    out["name"] = name;
    out["command"] = command;
    out["args"] = *args;
    out["cwd"] = cwd;
    out["timeoutMs"] = js::number(timeout_ms);
    out["kinds"] = std::move(kinds);
    out["runtime"] = runtime != nullptr && runtime->get<bool>();
    out["always"] = always != nullptr && always->get<bool>();
    out["database"] = database != nullptr && database->get<bool>();
    return out;
}

// Object.keys order: array-index keys ascending, then the rest in insertion order.
std::vector<std::string> object_keys(const Json& value) {
    std::vector<std::pair<double, std::string>> indices;
    std::vector<std::string> rest;
    for (auto it = value.begin(); it != value.end(); ++it) {
        const std::string& key = it.key();
        const bool canonical = is_digits(key) && (key == "0" || key[0] != '0') && key.size() <= 10;
        const double number = canonical ? std::stod(key) : -1;
        if (canonical && number < 4294967295.0) indices.emplace_back(number, key);
        else rest.push_back(key);
    }
    std::sort(indices.begin(), indices.end());
    std::vector<std::string> keys;
    for (auto& [unused, key] : indices) keys.push_back(std::move(key));
    for (auto& key : rest) keys.push_back(std::move(key));
    return keys;
}

// /^(?:(?:discord|slack):[A-Za-z0-9_.-]+|concordia)$/
bool is_notify_target(std::string_view target) {
    if (target == "concordia") return true;
    std::string_view name;
    if (target.rfind("discord:", 0) == 0) name = target.substr(8);
    else if (target.rfind("slack:", 0) == 0) name = target.substr(6);
    else return false;
    return !name.empty() && std::all_of(name.begin(), name.end(), [](char c) { return is_ascii_word(c, "_.-"); });
}

Json session_id_of(const Json* value) {
    if (js::nullish(value) || (js::is_string(value) && js::trim(value->get_ref<const std::string&>()).empty())) return nullptr;
    return text(value, "session_id", 128);
}

int two_digits(std::string_view text, std::size_t at) {
    if (at + 2 > text.size() || !is_digits(text.substr(at, 2))) return -1;
    return (text[at] - '0') * 10 + (text[at + 1] - '0');
}

} // namespace

Json validate_augur_block_timeout(const Json* value) {
    if (value == nullptr) return js::number(kDefaultAugurBlockTimeoutMs);
    if (!is_integer(value) || value->get<double>() < 1 || value->get<double>() > kMaxAugurBlockTimeoutMs)
        fail("augur_block_timeout_ms must be an integer from 1 to " + number_text(kMaxAugurBlockTimeoutMs) + ".");
    return *value;
}

std::string review_lane_from_opt_in(const Json* value, std::string_view field) {
    if (value == nullptr || (value->is_boolean() && !value->get<bool>())) return "standard";
    if (value->is_boolean()) return "fast";
    fail(std::string(field) + " must be a boolean.");
}

std::string assert_repository_workflow(const Json* value, std::string_view label) {
    if (js::equals(value, "revisor") || js::equals(value, "github")) return value->get<std::string>();
    throw js::ThrownError("RevisorError", std::string(label) + " must be one of revisor, github.");
}

bool iso_timestamp_parses(std::string_view text) {
    // YYYY-MM-DD[Tt]HH:MM(:SS(.F+)?)?([Zz]|[+-]HH:?MM)? with V8's ranges; the caller has checked
    // the date and the 'T'.
    if (text.size() < 11 || !is_digits(text.substr(0, 4)) || text[4] != '-' || text[7] != '-') return false;
    const int month = two_digits(text, 5);
    const int day = two_digits(text, 8);
    if (month < 1 || month > 12 || day < 1 || day > 31) return false;
    if (text.size() < 11 || (text[10] != 'T' && text[10] != 't')) return false;
    std::size_t at = 11;
    const int hour = two_digits(text, at);
    if (hour < 0 || at + 2 >= text.size() || text[at + 2] != ':') return false;
    const int minute = two_digits(text, at + 3);
    if (minute < 0) return false;
    at += 5;
    int second = 0;
    int millis = 0;
    if (at < text.size() && text[at] == ':') {
        second = two_digits(text, at + 1);
        if (second < 0) return false;
        at += 3;
        if (at < text.size() && text[at] == '.') {
            std::size_t digits = 0;
            while (at + 1 + digits < text.size() && text[at + 1 + digits] >= '0' && text[at + 1 + digits] <= '9') {
                if (digits < 3) millis = millis * 10 + (text[at + 1 + digits] - '0');
                ++digits;
            }
            if (digits == 0) return false;
            at += 1 + digits;
        }
    }
    if (at < text.size()) {
        const char zone = text[at];
        if (zone == 'Z' || zone == 'z') {
            ++at;
        } else if (zone == '+' || zone == '-') {
            const int zone_hour = two_digits(text, at + 1);
            if (zone_hour < 0 || zone_hour > 23) return false;
            std::size_t next = at + 3;
            if (next < text.size() && text[next] == ':') ++next;
            const int zone_minute = two_digits(text, next);
            if (zone_minute < 0 || zone_minute > 59) return false;
            at = next + 2;
        } else {
            return false;
        }
    }
    if (at != text.size()) return false;
    if (hour == 24) return minute == 0 && second == 0 && millis == 0;
    return hour < 24 && minute < 60 && second < 60;
}

Json validate_repository_registration(const Json* body) {
    const Json& input = *object(body, "Request body");
    const std::string repository = text(js::get(&input, "repository"), "repository");
    if (!is_repository_name(repository)) fail("repository is invalid.");
    const std::string root_path = text(js::get(&input, "root_path"), "root_path", 1'000);
    if (!path_is_absolute(root_path)) fail("root_path must be absolute.");
    if (std::any_of(root_path.begin(), root_path.end(), [](char c) { return (c >= 0 && c <= 0x1f) || c == 0x7f; }))
        fail("root_path must not contain control characters.");
    static const Json main_ref = "main";
    const std::string base_ref = git_ref(js::coalesce(js::get(&input, "base_ref"), &main_ref), "base_ref");
    const Json* cases = js::get(&input, "test_cases");
    if (!js::is_array(cases) || cases->empty()) fail("At least one test case is required when registering a repository.");
    if (cases->size() > 32) fail("Too many test cases.");
    Json test_cases = Json::array();
    for (std::size_t i = 0; i < cases->size(); ++i) test_cases.push_back(test_case((*cases)[i], i));
    std::set<std::string> names;
    for (const Json& candidate : test_cases) names.insert(candidate["name"].get<std::string>());
    if (names.size() != test_cases.size()) fail("Test case names must be unique.");
    const Json* workflow_value = js::get(&input, "workflow");
    const Json workflow = js::nullish(workflow_value) ? Json(nullptr) : Json(assert_repository_workflow(workflow_value, "workflow"));
    const Json notify = repository_notify(js::get(&input, "notify"));
    // validateReviewCheckout (src/review-checkout.mjs): unset stays unset (= full).
    std::string review_checkout;
    if (const Json* mode = js::get(&input, "review_checkout"); !js::nullish(mode)) {
        if (!mode->is_string() || (mode->get<std::string>() != "full" && mode->get<std::string>() != "sparse"))
            fail("review_checkout must be one of full, sparse.");
        review_checkout = mode->get<std::string>();
    }
    Json out = Json::object();
    out["repository"] = repository;
    out["rootPath"] = root_path;
    out["baseRef"] = base_ref;
    out["testCases"] = std::move(test_cases);
    out["augurBlockTimeoutMs"] = validate_augur_block_timeout(js::get(&input, "augur_block_timeout_ms"));
    if (js::truthy(&workflow)) out["workflow"] = workflow;
    if (!notify.is_null()) out["notify"] = notify;
    if (!review_checkout.empty()) out["reviewCheckout"] = review_checkout;
    return out;
}

Json repository_notify(const Json* value) {
    if (js::nullish(value)) return nullptr;
    const Json& input = *object(value, "notify");
    Json notify = Json::object();
    for (const std::string& key : object_keys(input)) {
        if (std::find(kNotifyEvents.begin(), kNotifyEvents.end(), key) == kNotifyEvents.end())
            fail("notify." + key + " is not a supported event (release, merged).");
        const Json targets = string_list(&input[key], "notify." + key);
        for (const Json& target : targets)
            if (!is_notify_target(target.get_ref<const std::string&>()))
                fail("notify." + key + " targets must be discord:<name>, slack:<name>, or concordia.");
        if (!targets.empty()) notify[key] = targets;
    }
    return notify.empty() ? Json(nullptr) : notify;
}

Json validate_pull_request_submission(const Json* body) {
    const Json& input = *object(body, "Request body");
    const std::string repository = text(js::get(&input, "repository"), "repository");
    if (!is_repository_name(repository)) fail("repository is invalid.");
    Json out = Json::object();
    out["repository"] = repository;
    out["title"] = japanese_text(js::get(&input, "title"), "PR title", 256);
    out["body"] = pr_content(js::get(&input, "body"));
    out["sourceLinks"] = source_links(js::get(&input, "source_links"));
    static const Json local = "local";
    out["author"] = text(js::coalesce(js::get(&input, "author"), &local), "author", 100);
    out["draft"] = false;
    out["labels"] = string_list(js::get(&input, "labels"), "labels");
    out["assignees"] = string_list(js::get(&input, "assignees"), "assignees");
    out["reviewers"] = string_list(js::get(&input, "reviewers"), "reviewers");
    out["headRef"] = git_ref(js::get(&input, "head_ref"), "head_ref");
    if (const Json* base = js::get(&input, "base_ref")) out["baseRef"] = git_ref(base, "base_ref");
    out["reviewLane"] = review_lane_from_opt_in(js::get(&input, "fast_lane"));
    out["sessionId"] = session_id_of(js::get(&input, "session_id"));
    return out;
}

Json validate_fast_lane_promotion(const Json* body) {
    if (js::nullish(body)) return Json{{"sessionId", nullptr}};
    const Json& input = *object(body, "Request body");
    return Json{{"sessionId", session_id_of(js::get(&input, "session_id"))}};
}

Json validate_review_retry(const Json* body) {
    if (js::nullish(body)) return Json{{"fastLane", false}};
    const Json& input = *object(body, "Request body");
    return Json{{"fastLane", review_lane_from_opt_in(js::get(&input, "fast_lane")) == "fast"}};
}

Json validate_external_verification(const Json* body) {
    const Json& input = *object(body, "Request body");
    const Json* source = js::get(&input, "source");
    if (!js::equals(source, "augur")) fail("source is unsupported.");
    const Json* head = js::get(&input, "headSha");
    if (!is_sha(head)) fail("headSha must be a 40-character hexadecimal SHA.");
    std::string head_sha = head->get<std::string>();
    for (char& c : head_sha)
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    if (!js::equals(js::get(&input, "decision"), "accept")) fail("decision must be accept.");
    const Json* at = js::get(&input, "at");
    if (!js::is_string(at)) fail("at must be an ISO timestamp.");
    const auto& at_text = at->get_ref<const std::string&>();
    const bool shaped = at_text.size() >= 11 && is_digits(std::string_view(at_text).substr(0, 4)) && at_text[4] == '-'
                        && is_digits(std::string_view(at_text).substr(5, 2)) && at_text[7] == '-'
                        && is_digits(std::string_view(at_text).substr(8, 2)) && at_text[10] == 'T';
    if (!shaped || !iso_timestamp_parses(at_text)) fail("at must be an ISO timestamp.");
    const Json& summary_input = *object(js::get(&input, "summary"), "summary");
    Json summary = Json::object();
    for (const char* key : {"total", "passed", "failed", "skipped", "error"})
        summary[key] = non_negative_integer(js::get(&summary_input, key), std::string("summary.") + key);
    if (const Json* contracts = js::get(&summary_input, "contracts")) {
        const Json& contracts_input = *object(contracts, "summary.contracts");
        Json counts = Json::object();
        for (const char* key : {"covered", "violated", "uncovered"})
            counts[key] = non_negative_integer(js::get(&contracts_input, key), std::string("summary.contracts.") + key);
        summary["contracts"] = std::move(counts);
    }
    const Json& bundle = *object(js::get(&input, "bundle"), "bundle");
    Json out = Json::object();
    out["source"] = "augur";
    out["headSha"] = head_sha;
    out["runId"] = text(js::get(&input, "runId"), "runId");
    out["decision"] = "accept";
    out["by"] = text(js::get(&input, "by"), "by");
    out["at"] = at_text;
    out["summary"] = std::move(summary);
    const std::string kind = text(js::get(&bundle, "kind"), "bundle.kind");
    const Json* ids = js::get(&bundle, "testIds");
    if (!js::is_array(ids)) fail("bundle.testIds must be an array.");
    Json test_ids = Json::array();
    for (std::size_t i = 0; i < ids->size(); ++i)
        test_ids.push_back(text(&(*ids)[i], "bundle.testIds[" + std::to_string(i) + "]"));
    out["bundle"] = Json{{"kind", kind}, {"testIds", std::move(test_ids)}};
    out["reportUrl"] = nullable_string(js::get(&input, "reportUrl"), "reportUrl");
    out["note"] = nullable_string(js::get(&input, "note"), "note", 2'000);
    return out;
}

} // namespace revisor::logic
