// Domain: ui-http-boundary
#include "server/request_routes.hpp"

#include "lapilli/url.hpp"

namespace revisor::server::detail {
namespace {

const CliRoute kCliRoutes[] = {
    {"GET", "/v1/local-prs/number/", "", "pullRequestByNumber"},
    {"POST", "/v1/local-prs/", "/bypass-merge", "bypassMerge"},
    {"POST", "/v1/local-prs/", "/force-retry", "forceRetry"},
    {"POST", "/v1/local-prs/", "/bypass-reviewed", "bypassReviewed"},
    {"PATCH", "/v1/repositories/", "/workflow", "repositoryWorkflow"},
    {"POST", "/v1/repositories/", "/push-guard", "pushGuard"},
    {"POST", "/v1/publish-pending", nullptr, "publishPending"},
    {"POST", "/v1/sweep", nullptr, "sweep"},
    {"POST", "/v1/push-handoffs", nullptr, "createHandoff"},
    {"GET", "/v1/push-handoffs/", "", "findHandoff"},
    {"POST", "/v1/push-handoffs/", "/transition", "transitionHandoff"},
};

bool is_cli_api(std::string_view path) {
    for (const auto& route : kCliRoutes)
        if (route_match(route, path)) return true;
    return false;
}

/** QUIZ_ID = ([a-z]+-[A-Za-z0-9._-]+) as a whole string. */
bool is_quiz_id(std::string_view id) {
    std::size_t i = 0;
    while (i < id.size() && id[i] >= 'a' && id[i] <= 'z') ++i;
    if (i == 0 || i >= id.size() || id[i] != '-') return false;
    if (i + 1 >= id.size()) return false;
    for (std::size_t j = i + 1; j < id.size(); ++j) {
        const char c = id[j];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'
            || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

} // namespace

std::span<const CliRoute> cli_routes() { return kCliRoutes; }

std::optional<std::string> segment(std::string_view path, std::string_view prefix, std::string_view suffix) {
    if (path.size() <= prefix.size() + suffix.size()) return std::nullopt;
    if (path.substr(0, prefix.size()) != prefix) return std::nullopt;
    if (path.substr(path.size() - suffix.size()) != suffix) return std::nullopt;
    const std::string_view middle = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    if (middle.empty() || middle.find('/') != std::string_view::npos) return std::nullopt;
    return std::string(middle);
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

std::optional<std::string> route_match(const CliRoute& route, std::string_view path) {
    if (route.suffix == nullptr) {
        if (path == route.prefix) return std::string();
        return std::nullopt;
    }
    return segment(path, route.prefix, route.suffix);
}

bool is_state_path(std::string_view path) { return path == kStateWaitPath || path == kStateListPath; }

bool is_quiz_path(std::string_view path, std::string_view prefix) {
    return path == prefix || (starts_with(path, prefix) && path.size() > prefix.size() && path[prefix.size()] == '/');
}

bool is_local_api(std::string_view path) {
    return path == "/v1/repositories" || segment(path, "/v1/repositories/", "/changes")
        || segment(path, "/v1/repositories/", "/releases") || segment(path, "/v1/repositories/", "/release-state")
        || segment(path, "/v1/repositories/", "/notify") || path == "/v1/local-prs"
        || starts_with(path, "/v1/local-prs/") || path == "/v1/test-workflow" || path == "/v1/review-work"
        || path == "/v1/service-versions" || is_state_path(path) || is_cli_api(path) || is_quiz_path(path, "/v1/quizzes");
}

std::optional<std::string> quiz_segment(std::string_view path, std::string_view suffix) {
    auto id = segment(path, "/", suffix);
    if (!id || !is_quiz_id(*id)) return std::nullopt;
    return id;
}

std::optional<RequestUrl> request_url(std::string_view target, const std::string& base_text) {
    const auto base = lapilli::url::parse(base_text);
    if (!base) return std::nullopt;
    const auto url = lapilli::url::resolve(target, *base);
    if (!url) return std::nullopt;
    return RequestUrl{url->pathname, url->search};
}

lapilli::url::QueryList query_of(const std::string& search) {
    return lapilli::url::parse_query(search.empty() ? std::string_view() : std::string_view(search).substr(search[0] == '?' ? 1 : 0));
}

bool header_equals(const std::optional<std::string>& value, std::string_view text) { return value && *value == text; }

} // namespace revisor::server::detail
