// Domain: node-semantics
// node:path ported from Node's lib/path.js (normalizeString and the posix / win32 functions the
// CLI uses). win32 keeps Node's drive and UNC root rules; reserved device names are not special.
#include "common/node_path.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace revisor::node_path {
namespace {

bool posix_sep(char c) { return c == '/'; }
bool win_sep(char c) { return c == '/' || c == '\\'; }
bool drive_letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

template <typename IsSep>
std::string normalize_string(std::string_view path, bool allow_above_root, char separator, IsSep is_sep) {
    std::string res;
    std::size_t last_segment_length = 0;
    long last_slash = -1;
    int dots = 0;
    char code = 0;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        if (i < path.size()) code = path[i];
        else if (is_sep(code)) break;
        else code = '/';
        if (is_sep(code)) {
            if (last_slash == static_cast<long>(i) - 1 || dots == 1) {
                // NOOP
            } else if (dots == 2) {
                if (res.size() < 2 || last_segment_length != 2 || res[res.size() - 1] != '.' || res[res.size() - 2] != '.') {
                    if (res.size() > 2) {
                        const auto last_index = res.rfind(separator);
                        if (last_index == std::string::npos) {
                            res.clear();
                            last_segment_length = 0;
                        } else {
                            res.resize(last_index);
                            const auto again = res.rfind(separator);
                            last_segment_length = res.size() - 1 - (again == std::string::npos ? static_cast<std::size_t>(-1) : again);
                        }
                        last_slash = static_cast<long>(i);
                        dots = 0;
                        continue;
                    }
                    if (!res.empty()) {
                        res.clear();
                        last_segment_length = 0;
                        last_slash = static_cast<long>(i);
                        dots = 0;
                        continue;
                    }
                }
                if (allow_above_root) {
                    res += res.empty() ? ".." : std::string(1, separator) + "..";
                    last_segment_length = 2;
                }
            } else {
                const std::string_view segment = path.substr(static_cast<std::size_t>(last_slash + 1),
                                                             i - static_cast<std::size_t>(last_slash + 1));
                if (!res.empty()) {
                    res += separator;
                    res += segment;
                } else {
                    res = std::string(segment);
                }
                last_segment_length = i - static_cast<std::size_t>(last_slash) - 1;
            }
            last_slash = static_cast<long>(i);
            dots = 0;
        } else if (code == '.' && dots != -1) {
            ++dots;
        } else {
            dots = -1;
        }
    }
    return res;
}

std::string join_with(const std::vector<std::string>& parts, char separator) {
    std::string joined;
    for (const std::string& part : parts) {
        if (part.empty()) continue;
        if (!joined.empty()) joined += separator;
        joined += part;
    }
    return joined;
}

} // namespace

namespace posix {

std::string normalize(std::string_view path) {
    if (path.empty()) return ".";
    const bool absolute = path.front() == '/';
    const bool trailing = path.back() == '/';
    std::string out = normalize_string(path, !absolute, '/', posix_sep);
    if (out.empty()) {
        if (absolute) return "/";
        return trailing ? "./" : ".";
    }
    if (trailing) out += '/';
    return absolute ? "/" + out : out;
}

std::string join(const std::vector<std::string>& parts) {
    const std::string joined = join_with(parts, '/');
    return joined.empty() ? "." : normalize(joined);
}

std::string resolve(const std::vector<std::string>& parts, std::string_view cwd) {
    std::string resolved;
    bool absolute = false;
    for (std::size_t i = parts.size() + 1; i-- > 0 && !absolute;) {
        const std::string path = i == 0 ? std::string(cwd) : parts[i - 1];
        if (path.empty()) continue;
        resolved = resolved.empty() ? path : path + "/" + resolved;
        absolute = path.front() == '/';
    }
    resolved = normalize_string(resolved, !absolute, '/', posix_sep);
    if (absolute) return "/" + resolved;
    return resolved.empty() ? "." : resolved;
}

std::string dirname(std::string_view path) {
    if (path.empty()) return ".";
    const bool has_root = path.front() == '/';
    long end = -1;
    bool matched_slash = true;
    for (std::size_t i = path.size() - 1; i >= 1; --i) {
        if (path[i] == '/') {
            if (!matched_slash) {
                end = static_cast<long>(i);
                break;
            }
        } else {
            matched_slash = false;
        }
    }
    if (end == -1) return has_root ? "/" : ".";
    if (has_root && end == 1) return "//";
    return std::string(path.substr(0, static_cast<std::size_t>(end)));
}

bool is_absolute(std::string_view path) { return !path.empty() && path.front() == '/'; }

std::string basename(std::string_view path) {
    std::size_t end = path.size();
    while (end > 0 && path[end - 1] == '/') --end;
    if (end == 0) return "";
    const std::size_t slash = path.substr(0, end).find_last_of('/');
    const std::size_t start = slash == std::string_view::npos ? 0 : slash + 1;
    return std::string(path.substr(start, end - start));
}

} // namespace posix

namespace win32 {
namespace {

struct Root {
    std::string device;
    bool has_device = false;
    bool absolute = false;
    std::size_t end = 0;
    /** A UNC path that is only `\\server\share` (normalize answers it whole). */
    std::optional<std::string> whole;
};

Root root_of(std::string_view path) {
    Root root;
    const std::size_t len = path.size();
    if (len == 0) return root;
    if (win_sep(path[0])) {
        root.absolute = true;
        if (len > 1 && win_sep(path[1])) {
            std::size_t j = 2;
            std::size_t last = j;
            while (j < len && !win_sep(path[j])) ++j;
            if (j < len && j != last) {
                const std::string first(path.substr(last, j - last));
                last = j;
                while (j < len && win_sep(path[j])) ++j;
                if (j < len && j != last) {
                    last = j;
                    while (j < len && !win_sep(path[j])) ++j;
                    if (j == len) {
                        root.whole = "\\\\" + first + "\\" + std::string(path.substr(last)) + "\\";
                        root.end = len;
                        return root;
                    }
                    if (j != last) {
                        root.device = "\\\\" + first + "\\" + std::string(path.substr(last, j - last));
                        root.has_device = true;
                        root.end = j;
                    }
                }
            }
        } else {
            root.end = 1;
        }
    } else if (len > 1 && drive_letter(path[0]) && path[1] == ':') {
        root.device = std::string(path.substr(0, 2));
        root.has_device = true;
        root.end = 2;
        if (len > 2 && win_sep(path[2])) {
            root.absolute = true;
            root.end = 3;
        }
    }
    return root;
}

} // namespace

std::string normalize(std::string_view path) {
    const std::size_t len = path.size();
    if (len == 0) return ".";
    if (len == 1) return path[0] == '/' ? "\\" : std::string(path);
    const Root root = root_of(path);
    if (root.whole) return *root.whole;
    std::string tail = root.end < len ? normalize_string(path.substr(root.end), !root.absolute, '\\', win_sep) : "";
    if (tail.empty() && !root.absolute) tail = ".";
    if (!tail.empty() && win_sep(path[len - 1])) tail += '\\';
    if (!root.has_device) return root.absolute ? "\\" + tail : tail;
    return root.absolute ? root.device + "\\" + tail : root.device + tail;
}

std::string join(const std::vector<std::string>& parts) {
    const std::string joined = join_with(parts, '\\');
    return joined.empty() ? "." : normalize(joined);
}

std::string resolve(const std::vector<std::string>& parts, std::string_view cwd) {
    std::string resolved(cwd);
    for (const std::string& part : parts) {
        if (part.empty()) continue;
        resolved = is_absolute(part) ? part : resolved + "\\" + part;
    }
    std::string out = normalize(resolved);
    while (out.size() > 3 && out.back() == '\\') out.pop_back();
    return out;
}

std::string dirname(std::string_view path) {
    if (path.empty()) return ".";
    const Root root = root_of(path);
    if (root.whole) return std::string(path);
    const std::size_t root_end = root.end;
    long end = -1;
    bool matched_slash = true;
    for (std::size_t i = path.size() - 1; i >= root_end && i > 0; --i) {
        if (win_sep(path[i])) {
            if (!matched_slash) {
                end = static_cast<long>(i);
                break;
            }
        } else {
            matched_slash = false;
        }
        if (i == root_end) break;
    }
    if (end == -1) {
        if (root_end == 0) return ".";
        return std::string(path.substr(0, root_end));
    }
    return std::string(path.substr(0, static_cast<std::size_t>(end)));
}

bool is_absolute(std::string_view path) {
    if (path.empty()) return false;
    if (win_sep(path[0])) return true;
    return path.size() > 2 && drive_letter(path[0]) && path[1] == ':' && win_sep(path[2]);
}

std::string basename(std::string_view path) {
    std::size_t start = 0;
    if (path.size() >= 2 && path[1] == ':' && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'))) {
        start = 2;
    }
    std::size_t end = path.size();
    while (end > start && win_sep(path[end - 1])) --end;
    if (end <= start) return "";
    std::size_t begin = end;
    while (begin > start && !win_sep(path[begin - 1])) --begin;
    return std::string(path.substr(begin, end - begin));
}

} // namespace win32

#ifdef _WIN32
namespace here = win32;
char separator() { return '\\'; }
#else
namespace here = posix;
char separator() { return '/'; }
#endif

std::string normalize(std::string_view path) { return here::normalize(path); }
std::string join(const std::vector<std::string>& parts) { return here::join(parts); }
std::string resolve(const std::vector<std::string>& parts) { return here::resolve(parts, cwd()); }
std::string dirname(std::string_view path) { return here::dirname(path); }
std::string basename(std::string_view path) { return here::basename(path); }
bool is_absolute(std::string_view path) { return here::is_absolute(path); }

std::string cwd() {
    const std::u8string text = std::filesystem::current_path().u8string();
    return std::string(text.begin(), text.end());
}

} // namespace revisor::node_path
