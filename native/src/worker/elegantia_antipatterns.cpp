// Domain: review-antipattern-perspective
#include "worker/elegantia_antipatterns.hpp"

#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "lapilli/url.hpp"
#include "worker/loopback_http.hpp"
#include "worker/support.hpp"

namespace revisor::worker {

using namespace detail;

namespace {

constexpr std::size_t kMaxItems = 40;
constexpr std::size_t kMaxTextLength = 600;
constexpr std::size_t kMaxDetect = 8;

Json bounded_text(const Json* value) {
    if (!is_string(value)) return nullptr;
    const std::string trimmed = js::trim(value->get<std::string>());
    if (trimmed.empty()) return nullptr;
    return js::slice_units(trimmed, kMaxTextLength);
}

Json elegantia_unavailable(const std::string& reason, const ElegantiaCacheEntry* cached, const std::string& now) {
    Json out = Json::object();
    if (cached != nullptr) {
        out["status"] = "stale";
        out["items"] = cached->items;
        out["skipped"] = cached->skipped;
        out["fetchedAt"] = cached->fetched_at;
    } else {
        out["status"] = "unavailable";
        out["items"] = Json::array();
        out["skipped"] = 0;
        out["fetchedAt"] = nullptr;
    }
    out["reason"] = reason;
    out["checkedAt"] = now;
    return out;
}

} // namespace

Json normalize_antipattern(const Json* value) {
    if (!js::truthy(value) || !is_object_like(value)) return nullptr;
    const Json* raw_id = member(value, "id");
    const std::string id = is_string(raw_id) ? js::trim(raw_id->get<std::string>()) : "";
    const Json title = bounded_text(member(value, "title"));
    const Json fix = bounded_text(member(value, "fix"));
    Json detect = Json::array();
    const Json* raw_detect = member(value, "detect");
    if (js::is_array(raw_detect)) {
        for (const Json& entry : *raw_detect) {
            const Json bounded = bounded_text(&entry);
            if (js::truthy(&bounded) && detect.size() < kMaxDetect) detect.push_back(bounded);
        }
    }
    static const js::JsRegex antipattern_id(R"(^AP[0-9A-Za-z-]{1,40}$)");
    if (!antipattern_id.test(id) || title.is_null() || fix.is_null() || detect.empty()) return nullptr;
    Json out = Json::object();
    out["id"] = id;
    out["title"] = title;
    out["detect"] = detect;
    out["fix"] = fix;
    return out;
}

ElegantiaCache& default_elegantia_cache() {
    static ElegantiaCache cache;
    return cache;
}

Json fetch_elegantia_antipatterns(const ElegantiaFetch& options) {
    const auto clock = options.clock ? options.clock : std::function<long long()>(js::now_millis);
    const std::string now = js::iso_time(clock());
    std::string url;
    if (options.base_url && !options.base_url->empty()) {
        url = *options.base_url;
    } else {
        try {
            url = resolve_service_loopback_url(options.cwd, "elegantia");
        } catch (const std::exception& error) {
            return elegantia_unavailable(std::string("port resolution failed: ") + error.what(), nullptr, now);
        }
    }
    ElegantiaCache& cache = options.cache != nullptr ? *options.cache : default_elegantia_cache();
    ElegantiaCacheEntry* cached = nullptr;
    for (auto& [key, entry] : cache)
        if (key == url) cached = &entry;
    if (cached != nullptr && clock() - cached->stored_at < options.fresh_ms) {
        Json out = Json::object();
        out["status"] = "cached";
        out["items"] = cached->items;
        out["skipped"] = cached->skipped;
        out["fetchedAt"] = cached->fetched_at;
        out["reason"] = nullptr;
        out["checkedAt"] = now;
        return out;
    }
    if (!options.fetch_available || (options.transport && !*options.transport))
        return elegantia_unavailable("fetch is unavailable", cached, now);
    const HttpTransport transport = options.transport ? *options.transport : default_http_transport();
    Json raw;
    try {
        const auto base = lapilli::url::parse(url);
        const auto target = base ? lapilli::url::resolve("/api/antipatterns", *base) : std::nullopt;
        if (!target) plain_error("request failed");
        HttpFailure failure;
        const auto response = transport("GET", target->href(), "", std::chrono::milliseconds(options.timeout_ms), &failure);
        if (!response) {
            if (failure.timed_out) plain_error("timed out after " + std::to_string(options.timeout_ms) + "ms");
            plain_error("request failed");
        }
        if (response->status < 200 || response->status > 299) plain_error("HTTP " + std::to_string(response->status));
        const Json payload = js::parse_json(js::decode_utf8_lossy(response->body));
        const Json* items = member(&payload, "items");
        if (!js::truthy(&payload) || !js::is_array(items)) plain_error("invalid response");
        raw = *items;
    } catch (const std::exception& error) {
        return elegantia_unavailable(message_of(error), cached, now);
    }
    Json items = Json::array();
    for (const Json& entry : raw) {
        const Json normalized = normalize_antipattern(&entry);
        if (!normalized.is_null() && items.size() < kMaxItems) items.push_back(normalized);
    }
    const Json skipped = static_cast<std::int64_t>(raw.size()) - static_cast<std::int64_t>(items.size());
    ElegantiaCacheEntry stored{items, skipped, now, clock()};
    if (cached != nullptr) *cached = stored;
    else cache.emplace_back(url, stored);
    Json out = Json::object();
    out["status"] = "fetched";
    out["items"] = items;
    out["skipped"] = skipped;
    out["fetchedAt"] = now;
    out["reason"] = nullptr;
    out["checkedAt"] = now;
    return out;
}

} // namespace revisor::worker
