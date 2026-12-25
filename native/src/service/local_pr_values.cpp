// Domain: local-pr-lifecycle
// @spec SPEC-NATIVE-NODE-VALUES
#include "service/local_pr_values.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"

namespace revisor::service::detail {

void fail(const std::string& message, const char* code) {
    throw js::ThrownError("Error", message, code);
}

Json undefined() { return Json(Json::value_t::discarded); }

const Json& json_true() {
    static const Json value = true;
    return value;
}

bool missing(const Json& value) { return value.is_discarded() || value.is_null(); }

const Json* get(const Json& object, std::string_view key) { return js::get(&object, key); }

std::string text(const Json* value) { return js::to_string(value); }

void put(Json& target, const char* key, const Json* value) {
    if (value != nullptr && !value->is_discarded()) target[key] = *value;
}

Json coalesce(const Json* value, Json fallback) {
    return js::nullish(value) || value->is_discarded() ? std::move(fallback) : *value;
}

std::string normalize_review_lane(const Json* value) { return js::equals(value, "fast") ? "fast" : "standard"; }

Json array_of(std::initializer_list<Json> values) {
    Json array = Json::array();
    for (const Json& value : values) array.push_back(value);
    return array;
}

std::string error_message(const std::exception& error) { return error.what(); }

bool in_flight(const Json& pull_request) {
    return js::equals(get(pull_request, "checkStatus"), "queued") || js::equals(get(pull_request, "checkStatus"), "running");
}

} // namespace revisor::service::detail
