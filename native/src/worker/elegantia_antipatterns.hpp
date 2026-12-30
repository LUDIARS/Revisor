// Domain: review-antipattern-perspective
// The antipattern catalog of Elegantia: src/elegantia-antipatterns.mjs.
#pragma once

#include "lapilli/json.hpp"
#include "worker/loopback_http.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** normalizeAntipattern(value): { id, title, detect, fix } or null. */
Json normalize_antipattern(const Json* value);
struct ElegantiaCacheEntry {
    Json items;
    Json skipped;
    std::string fetched_at;
    long long stored_at = 0;
};
using ElegantiaCache = std::vector<std::pair<std::string, ElegantiaCacheEntry>>;
/** The process-lifetime cache fetchElegantiaAntipatterns uses by default. */
ElegantiaCache& default_elegantia_cache();
struct ElegantiaFetch {
    std::string cwd;
    std::optional<std::string> base_url;
    long long timeout_ms = 1'500;
    long long fresh_ms = 5 * 60'000;
    ElegantiaCache* cache = nullptr;        // nullptr: the default cache
    std::function<long long()> clock;       // empty: Date.now()
    std::optional<HttpTransport> transport; // empty: the default transport; set but empty: "fetch is unavailable"
    bool fetch_available = true;
};
/** fetchElegantiaAntipatterns(options): never throws. */
Json fetch_elegantia_antipatterns(const ElegantiaFetch& options);

} // namespace revisor::worker
