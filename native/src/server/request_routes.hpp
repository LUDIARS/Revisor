// Domain: ui-http-boundary
// Which handler a request path belongs to, and how paths and queries are read. Internal to server/.
#pragma once

#include "lapilli/url.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace revisor::server::detail {

/** /^prefix([^/]+)suffix$/: the middle part. */
std::optional<std::string> segment(std::string_view path, std::string_view prefix, std::string_view suffix);
bool starts_with(std::string_view text, std::string_view prefix);

struct CliRoute {
    const char* method;
    const char* prefix;
    /** nullptr: the whole path is `prefix` (no segment). */
    const char* suffix;
    const char* name;
};

/** server-cli-api.mjs ROUTES, in order. */
std::span<const CliRoute> cli_routes();
/** The segment of `path` that `route` captures (empty for a route without one), or nullopt. */
std::optional<std::string> route_match(const CliRoute& route, std::string_view path);
inline constexpr std::string_view kStateWaitPath = "/v1/state/wait";
inline constexpr std::string_view kStateListPath = "/v1/state/local-prs";
bool is_state_path(std::string_view path);
bool is_quiz_path(std::string_view path, std::string_view prefix);
/** Whether the loopback API answers this path; the pages answer the others. */
bool is_local_api(std::string_view path);
/** `/${QUIZ_ID}${suffix}` */
std::optional<std::string> quiz_segment(std::string_view path, std::string_view suffix);

struct RequestUrl {
    std::string pathname;
    std::string search;
};

/** new URL(target, base); nullopt where it throws. */
std::optional<RequestUrl> request_url(std::string_view target, const std::string& base_text);
lapilli::url::QueryList query_of(const std::string& search);
bool header_equals(const std::optional<std::string>& value, std::string_view text);

} // namespace revisor::server::detail
