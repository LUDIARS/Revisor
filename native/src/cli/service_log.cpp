// Domain: runtime-diagnostics
#include "cli/service_log.hpp"

#include "cli/push_guard.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/numbers.hpp"
#include "lapilli/fs.hpp"
#include "logic/leakage.hpp"

#include <cstdio>
#include <filesystem>
#include <set>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace revisor::cli {
namespace {

constexpr std::size_t kMaxValueLength = 4000;
constexpr std::size_t kMaxCollectionEntries = 100;
constexpr int kMaxNestingDepth = 8;
constexpr std::size_t kMaxRecordBytes = 64 * 1024;

/** String#replace(globalRegex, "$1<suffix>"). */
std::string replace_keeping_group(const js::JsRegex& regex, const std::string& text, std::string_view suffix) {
    std::string out;
    std::size_t from = 0;
    std::size_t copied = 0;
    const std::wstring units = js::to_units(text);
    std::wstring result;
    while (from <= units.size()) {
        const auto match = regex.exec(text, from);
        if (!match) break;
        result.append(units, copied, match->index - copied);
        result += js::to_units(match->groups.size() > 1 && match->groups[1] ? *match->groups[1] : "");
        result += js::to_units(suffix);
        copied = match->end;
        from = match->end == match->index ? match->end + 1 : match->end;
    }
    if (copied < units.size()) result.append(units, copied, std::wstring::npos);
    return js::from_units(result);
}

std::string safe_string(const std::string& value) {
    static const js::JsRegex header(
        "\\b((?:Authorization|Proxy-Authorization|Cookie|Set-Cookie|X-Api-Key)\\s*:\\s*)[^\\r\\n]+", "gi");
    static const js::JsRegex credential("\\b([a-z][a-z0-9+.-]*:\\/\\/)[^/\\s@]+@", "gi");
    std::string redacted = logic::redact_secret_lines(value);
    redacted = replace_keeping_group(header, redacted, "[redacted]");
    redacted = replace_keeping_group(credential, redacted, "[redacted]@");
    const std::size_t length = js::utf16_length(redacted);
    if (length <= kMaxValueLength) return redacted;
    return js::slice_units(redacted, kMaxValueLength) + "[truncated " + std::to_string(length - kMaxValueLength)
           + " chars]";
}

bool is_sensitive_field(std::string_view key) {
    static const std::set<std::string> names{"authorization", "proxyauthorization", "cookie", "setcookie", "token",
                                             "accesstoken", "refreshtoken", "idtoken", "apikey", "secret",
                                             "clientsecret", "password", "passwd", "privatekey", "credential",
                                             "credentials"};
    std::string normalized;
    for (char c : key) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= '0' && u <= '9') || (u >= 'a' && u <= 'z')) normalized += c;
        else if (u >= 'A' && u <= 'Z') normalized += static_cast<char>(u + 32);
    }
    if (names.count(normalized) != 0) return true;
    for (std::string_view suffix : {"token", "secret", "password", "privatekey", "apikey"}) {
        if (normalized.size() >= suffix.size() && normalized.compare(normalized.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

Json safe_value(const Json& value, int depth) {
    if (value.is_string()) return safe_string(value.get<std::string>());
    if (!value.is_object() && !value.is_array()) return value;
    if (depth >= kMaxNestingDepth) return "[truncated depth]";
    if (value.is_array()) {
        Json result = Json::array();
        std::size_t index = 0;
        for (const Json& entry : value) {
            if (index++ >= kMaxCollectionEntries) break;
            result.push_back(safe_value(entry, depth + 1));
        }
        if (value.size() > kMaxCollectionEntries) {
            result.push_back("[truncated " + std::to_string(value.size() - kMaxCollectionEntries) + " entries]");
        }
        return result;
    }
    Json result = Json::object();
    std::size_t index = 0;
    for (const auto& [key, entry] : value.items()) {
        if (index++ >= kMaxCollectionEntries) break;
        result[key] = is_sensitive_field(key) ? Json("[redacted]") : safe_value(entry, depth + 1);
    }
    if (value.size() > kMaxCollectionEntries) result["truncatedEntries"] = value.size() - kMaxCollectionEntries;
    return result;
}

long long current_pid() {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<long long>(::getpid());
#endif
}

void append_line(const std::string& directory, const std::string& file, const std::string& line) {
    std::error_code code;
    const auto native_directory = lapilli::fs::from_utf8(directory);
    if (!std::filesystem::exists(native_directory, code)) {
        std::filesystem::create_directories(native_directory, code);
        if (code) return;
#ifndef _WIN32
        ::chmod(native_directory.c_str(), 0700);
#endif
    }
    const auto native = lapilli::fs::from_utf8(node_path::join({directory, file}));
#ifdef _WIN32
    int fd = -1;
    if (_wsopen_s(&fd, native.c_str(), _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY, _SH_DENYNO,
                  _S_IREAD | _S_IWRITE) != 0 || fd < 0) {
        return;
    }
    (void)_write(fd, line.data(), js::narrow<unsigned>(line.size()));
    _close(fd);
#else
    const int fd = ::open(native.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    (void)!::write(fd, line.data(), line.size());
    ::close(fd);
#endif
}

} // namespace

Json build_log_record(std::string_view event, const Json& detail, std::string_view level, const std::string& timestamp,
                      long long pid) {
    static const std::set<std::string> reserved{"timestamp", "level", "event", "service", "pid"};
    Json record = Json::object();
    record["timestamp"] = timestamp;
    record["level"] = std::string(level);
    record["event"] = std::string(event);
    record["service"] = "revisor";
    record["pid"] = pid;
    if (!detail.is_object()) return record;
    std::size_t index = 0;
    for (const auto& [key, value] : detail.items()) {
        if (index++ >= kMaxCollectionEntries) break;
        if (reserved.count(key) != 0) continue;
        record[key] = is_sensitive_field(key) ? Json("[redacted]") : safe_value(value, 0);
    }
    if (detail.size() > kMaxCollectionEntries) record["truncatedDetailEntries"] = detail.size() - kMaxCollectionEntries;
    return record;
}

void service_log(const Env& env, std::ostream& err, std::string_view event, const Json& detail, std::string_view level) {
    std::string line;
    std::string timestamp;
    try {
        timestamp = now_iso();
        const long long pid = current_pid();
        Json record = build_log_record(event, detail, level, timestamp, pid);
        std::string serialized = lapilli::json::stringify(record);
        if (serialized.size() > kMaxRecordBytes) {
            const std::size_t bytes = serialized.size();
            record = Json::object();
            record["timestamp"] = timestamp;
            record["level"] = std::string(level);
            record["event"] = std::string(event);
            record["service"] = "revisor";
            record["pid"] = pid;
            record["truncatedRecordBytes"] = bytes;
            serialized = lapilli::json::stringify(record);
        }
        line = serialized + "\n";
    } catch (const std::exception&) {
        return;
    }
    err << line;
    err.flush();
    std::optional<std::string> root = env.non_empty("REVISOR_LOG_DIR");
    if (!root) root = env.non_empty("VESTIGIUM_LOGS_DIR");
    if (!root) return;
    try {
        append_line(node_path::join({*root, "revisor"}), timestamp.substr(0, 10) + ".jsonl", line);
    } catch (const std::exception&) {
        // Logging never stops the command; stderr already has the line.
    }
}

} // namespace revisor::cli
