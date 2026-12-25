// Domain: ui-http-boundary
// @spec SPEC-NATIVE-NODE-VALUES
#include "server/json_values.hpp"

#include "common/js_ops.hpp"
#include "server/request_handler.hpp"

#include <utility>

namespace revisor::server::detail {

void prune(Json& value) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end();) {
            if (it->is_discarded()) {
                it = value.erase(it);
            } else {
                prune(*it);
                ++it;
            }
        }
    } else if (value.is_array()) {
        for (Json& item : value) prune(item);
    }
}

Json object_of(std::initializer_list<std::pair<const char*, Json>> members) {
    Json out = Json::object();
    for (const auto& [key, value] : members) out[key] = value;
    return out;
}

Json args_of(std::initializer_list<Json> values) {
    Json out = Json::array();
    for (const Json& value : values) out.push_back(value);
    return out;
}

Json or_default(Json value, Json fallback) {
    return value.is_discarded() || value.is_null() ? std::move(fallback) : std::move(value);
}

bool truthy_value(const Json& value) { return !value.is_discarded() && js::truthy(&value); }

Json nullable(const std::optional<std::string>& value) { return value ? Json(*value) : Json(nullptr); }

Json string_array(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const auto& value : values) out.push_back(value);
    return out;
}

Json value_or_null(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return js::nullish(value) ? Json(nullptr) : *value;
}

Json value_or_undefined(const Json& object, const char* key) {
    const Json* value = js::get(&object, key);
    return value == nullptr ? undefined_value() : *value;
}

std::string template_text(const Json& value) {
    if (value.is_discarded()) return "undefined";
    return js::to_string(&value);
}

} // namespace revisor::server::detail
