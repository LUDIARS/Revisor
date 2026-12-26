// Domain: review-gate
#include "logic/unified_diff.hpp"

#include <lapilli/json.hpp>
#include <lapilli/text.hpp>

namespace revisor::logic {

const js::JsRegex& hunk_header() {
    static const js::JsRegex re(R"(^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@)");
    return re;
}

std::optional<std::string> diff_path(std::string_view raw) {
    if (raw == "/dev/null") return std::nullopt;
    std::string value(raw);
    if (!value.empty() && value.front() == '"') {
        const auto parsed = lapilli::json::try_parse(value);
        if (!parsed || !parsed->is_string()) return std::nullopt;
        value = parsed->get<std::string>();
    }
    if (lapilli::text::starts_with(value, "b/")) return value.substr(2);
    return value;
}

} // namespace revisor::logic
