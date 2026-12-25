// Domain: pr-notification
// @spec SPEC-NATIVE-NODE-VALUES
#include "worker/reporter_values.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"

#include <vector>

namespace revisor::worker::reporter_values {

const Json* member(const Json* object, std::string_view key) { return js::get(object, key); }

void put(Json& object, const std::string& key, const Json* value) {
    if (value == nullptr) {
        js::erase_key(object, key);
        return;
    }
    object[key] = *value;
}

Json value_or(const Json* value, Json fallback) { return js::nullish(value) ? std::move(fallback) : *value; }

const Json* ptr(const Json& value) { return value.is_discarded() ? nullptr : &value; }

std::string lower_string(const Json* value) { return js::to_lower_case(js::to_string(value)); }

std::vector<Json> array_items(const Json* value) {
    std::vector<Json> out;
    if (value != nullptr && value->is_array())
        for (const Json& item : *value) out.push_back(item);
    return out;
}

bool same_head(const Json* left, const Json* right) { return lower_string(left) == lower_string(right); }

} // namespace revisor::worker::reporter_values
