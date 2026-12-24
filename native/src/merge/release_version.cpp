// Domain: remote-publication
#include "merge/release_version.hpp"

#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"

#include "lapilli/url.hpp"

#include <algorithm>
#include <array>
#include <set>

namespace revisor::merge {

namespace {

using Version = std::array<long long, 3>;

constexpr long long kMaxSafeInteger = 9'007'199'254'740'991LL;

[[noreturn]] void fail(const std::string& message) { throw js::ThrownError("Error", message); }

/** Number(digits) when it is a safe integer. */
std::optional<long long> safe_integer(const std::string& digits) {
    const auto value = js::parse_integer<long long>(digits);
    if (!value || *value > kMaxSafeInteger) return std::nullopt;
    return value;
}

std::optional<Version> parse(const std::string& tag) {
    static const js::JsRegex kTag(R"(^v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$)");
    const auto match = kTag.exec(tag);
    if (!match) return std::nullopt;
    Version version{};
    for (std::size_t k = 0; k < 3; ++k) {
        const auto part = safe_integer(*match->groups[k + 1]);
        if (!part) return std::nullopt;
        version[k] = *part;
    }
    return version;
}

std::string format(const Version& version) {
    return "v" + std::to_string(version[0]) + "." + std::to_string(version[1]) + "." + std::to_string(version[2]);
}

std::string compare_url(const std::string& repository, const std::string& previous_tag, const std::string& tag) {
    // String(repository).split("/"): owner, name and nothing more.
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t slash = repository.find('/', start);
        parts.push_back(repository.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (parts.size() < 2 || parts[0].empty() || parts[1].empty() || (parts.size() > 2 && !parts[2].empty())) {
        js::throw_type_error("Invalid GitHub repository '" + repository + "'.");
    }
    using lapilli::url::encode_uri_component;
    return "https://github.com/" + encode_uri_component(parts[0]) + "/" + encode_uri_component(parts[1]) + "/compare/"
           + encode_uri_component(previous_tag) + "..." + encode_uri_component(tag);
}

std::string escape_markdown(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        if (c == '\\' || c == '`' || c == '*' || c == '_' || c == '[' || c == ']' || c == '<' || c == '>') out += '\\';
        out += c;
    }
    return out;
}

std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t k = 0; k < lines.size(); ++k) out += (k ? "\n" : "") + lines[k];
    return out;
}

/** String(sha).slice(0, 12) in UTF-16 units (a SHA is ASCII, so bytes). */
std::string short_sha(const std::string& sha) {
    const std::wstring units = js::to_units(sha);
    return js::from_units(std::wstring_view(units).substr(0, std::min<std::size_t>(12, units.size())));
}

std::string trim_js(const std::string& value) {
    const std::wstring units = js::to_units(value);
    auto is_space = [](wchar_t c) {
        return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\v' || c == L'\f' || c == 0xA0
               || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029
               || c == 0x202F || c == 0x205F || c == 0x3000;
    };
    std::size_t begin = 0;
    std::size_t end = units.size();
    while (begin < end && is_space(units[begin])) ++begin;
    while (end > begin && is_space(units[end - 1])) --end;
    return js::from_units(std::wstring_view(units).substr(begin, end - begin));
}

} // namespace

bool is_release_tag(const std::string& tag) {
    static const js::JsRegex kTag(R"(^v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)$)");
    return kTag.test(tag);
}

std::optional<std::string> latest_release_tag(const std::vector<std::string>& tags) {
    std::optional<Version> best;
    for (const std::string& tag : tags) {
        const auto version = parse(tag);
        if (version && (!best || *version > *best)) best = version;
    }
    if (!best) return std::nullopt;
    return format(*best);
}

std::string next_manual_release_tag(const std::string& current_version, const std::string& kind) {
    if (kind != "major" && kind != "minor") fail("Manual release kind must be 'major' or 'minor'.");
    const std::string current_tag = current_version.rfind('v', 0) == 0 ? current_version : "v" + current_version;
    const auto current = parse(current_tag);
    if (!current) fail("Current version '" + current_version + "' is not canonical.");
    const long long next_major = kind == "major" ? (*current)[0] + 1 : (*current)[0];
    const long long next_minor = kind == "major" ? 0 : (*current)[1] + 1;
    if (next_major > kMaxSafeInteger || next_minor > kMaxSafeInteger) {
        fail("Version cannot advance beyond '" + current_tag + "'.");
    }
    return "v" + std::to_string(next_major) + "." + std::to_string(next_minor) + ".0";
}

std::string classify_release_kind(const std::optional<std::string>& previous_tag, const std::string& next_tag) {
    const auto next = parse(next_tag);
    if (!next) fail("Release tag '" + next_tag + "' is not canonical.");
    if (!previous_tag) return "initial";
    const auto previous = parse(*previous_tag);
    if (!previous) fail("Release tag '" + *previous_tag + "' is not canonical.");
    const Version& n = *next;
    const Version& p = *previous;
    if (n[0] == p[0] + 1 && n[1] == 0 && n[2] == 0) return "major";
    if (n[0] == p[0] && n[1] == p[1] + 1 && n[2] == 0) return "minor";
    if (n[0] == p[0] && n[1] == p[1] && n[2] == p[2] + 1) return "patch";
    fail("Release transition '" + *previous_tag + "' -> '" + next_tag + "' is not sequential.");
}

ReleaseSelection select_release_tag(const std::vector<std::string>& released_tags, const std::string& local_version) {
    if (local_version == "uninitialized") return {std::nullopt, "none"};
    const std::string requested_tag = "v" + local_version;
    const auto requested = parse(requested_tag);
    if (!requested) fail("Local version '" + local_version + "' is not canonical.");
    const auto current_tag = latest_release_tag(released_tags);
    if (!current_tag) return {requested_tag, "initial"};
    if (requested_tag == *current_tag) return {std::nullopt, "none"};
    const Version current = *parse(*current_tag);
    const Version& r = *requested;
    const bool is_major = r[0] == current[0] + 1 && r[1] == 0 && r[2] == 0;
    const bool is_minor = r[0] == current[0] && r[1] == current[1] + 1 && r[2] == 0;
    if (!is_major && !is_minor) {
        fail("Local version '" + local_version + "' must equal '" + *current_tag
             + "' or declare its next human-selected major/minor version. Patch Releases are not created.");
    }
    return {requested_tag, is_major ? "major" : "minor"};
}

std::string compose_release_notes(const std::string& repository, const std::optional<std::string>& tag,
                                  const std::optional<std::string>& previous_tag, const std::string& kind,
                                  const std::vector<ReleaseChange>& changes) {
    if (kind == "initial") return "";
    if (kind != "major" && kind != "minor") {
        js::throw_type_error("Release Notes are created only for initial, major, or minor Releases.");
    }
    if (repository.empty() || !tag || tag->empty() || !previous_tag || previous_tag->empty()) {
        js::throw_type_error(kind + " release notes require repository, tag, and previousTag.");
    }
    const std::string label = kind == "major" ? "Major" : "Minor";
    std::vector<std::string> notes = {
        "## " + label + " version release",
        "",
        "Version transition: `" + *previous_tag + "` → `" + *tag + "`.",
        "",
        "## Changes since " + *previous_tag,
        "",
    };
    for (const ReleaseChange& change : changes) {
        notes.push_back("- " + escape_markdown(change.subject) + " (`" + short_sha(change.sha) + "`)");
    }
    if (changes.empty()) notes.emplace_back("- No commit differences.");
    notes.emplace_back("");
    notes.push_back("[Compare " + *previous_tag + "..." + *tag + "](" + compare_url(repository, *previous_tag, *tag) + ")");
    return join_lines(notes);
}

std::string compose_manual_release_notes(const ManualReleaseNotes& input) {
    if (input.kind != "major" && input.kind != "minor") {
        js::throw_type_error("Manual Release Notes require a major or minor kind.");
    }
    const std::string label = input.kind == "major" ? "Major" : "Minor";
    const std::string current_tag =
        input.current_version.rfind('v', 0) == 0 ? input.current_version : "v" + input.current_version;
    std::vector<std::string> notes = {
        "# " + input.title,
        trim_js(input.body),
        "",
        "## " + label + " version release",
        "Version transition: `" + current_tag + "` → `" + input.tag + "`.",
    };
    if (input.previous_tag && !input.previous_tag->empty()) {
        notes.push_back("[Compare " + *input.previous_tag + "..." + input.tag + "]("
                        + compare_url(input.repository, *input.previous_tag, input.tag) + ")");
    }
    notes.emplace_back("");
    notes.push_back("Commit: " + input.commit_sha);
    notes.emplace_back("Published from the Revisor Releases tab.");
    return join_lines(notes);
}

std::string resolve_version_root_path(const Json& repository) {
    if (repository.is_object() && repository.contains("registeredRootPath")) {
        const Json& registered = repository["registeredRootPath"];
        if (registered.is_string() && !trim_js(registered.get<std::string>()).empty()) {
            return registered.get<std::string>();
        }
        js::throw_type_error("The registered repository root path must be a non-empty string.");
    }
    if (repository.is_object() && repository.contains("rootPath") && repository["rootPath"].is_string()
        && !trim_js(repository["rootPath"].get<std::string>()).empty()) {
        return repository["rootPath"].get<std::string>();
    }
    js::throw_type_error("A repository with a root path is required to resolve the version file.");
}

} // namespace revisor::merge
