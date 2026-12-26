// Domain: service-link
#include "wire/params.hpp"

#include "common/js_ops.hpp"
#include "wire/contract.hpp"

#include "lapilli/text.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace revisor::wire {

using portus::Json;
using Record = lapilli::Json;

namespace {

constexpr double kMaxInteger = 9007199254740991.0;

Json number_to_wire(double value) {
    if (!std::isfinite(value)) return nullptr;
    if (std::floor(value) == value && std::fabs(value) <= kMaxInteger) return value;
    return js::number_to_string(value);
}

} // namespace

void refuse_params(const std::string& message) { throw Refused(ErrorCode::InvalidArgument, false, message); }

void known_members(const Json& params, std::initializer_list<std::string_view> names) {
    for (const auto& [name, value] : params.members()) {
        if (std::ranges::find(names, std::string_view(name)) == names.end()) refuse_params("unknown member");
    }
}

std::optional<std::string> optional_text(const Json& params, const char* name, std::size_t max) {
    const Json* value = params.find(name);
    if (value == nullptr) return std::nullopt;
    if (!value->is_string() || value->as_string().empty() || value->as_string().size() > max) refuse_params(std::string(name) + " is not valid");
    return value->as_string();
}

std::optional<std::int64_t> optional_integer(const Json& params, const char* name, std::int64_t min, std::int64_t max) {
    const Json* value = params.find(name);
    if (value == nullptr) return std::nullopt;
    const double number = value->as_number(-1);
    if (!value->is_number() || number < static_cast<double>(min) || number > static_cast<double>(max)) refuse_params(std::string(name) + " is out of range");
    return static_cast<std::int64_t>(number);
}

std::string required_text(const Json& params, const char* name, std::size_t max) {
    std::optional<std::string> value = optional_text(params, name, max);
    if (!value) refuse_params(std::string(name) + " is required");
    return *std::move(value);
}

bool flag(const Json& params, const char* name) {
    const Json* value = params.find(name);
    if (value == nullptr) return false;
    if (!value->is_bool()) refuse_params(std::string(name) + " must be true or false");
    return value->as_bool();
}

Json to_wire(const Record& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return number_to_wire(value.get<double>());
    if (value.is_string()) return lapilli::text::sanitize_utf8(value.get<std::string>());
    if (value.is_array()) {
        Json::Array items;
        items.reserve(value.size());
        for (const Record& item : value) items.push_back(to_wire(item));
        return items;
    }
    if (value.is_object()) {
        Json::Object members;
        members.reserve(value.size());
        for (const auto& [key, member] : value.items()) {
            if (!member.is_discarded()) members.emplace_back(lapilli::text::sanitize_utf8(key), to_wire(member));
        }
        return Json::from_members(std::move(members));
    }
    return nullptr;
}

Record from_wire(const Json& value) { return Record::parse(value.dump()); }

std::string text_of(const Record& record, const char* name) {
    const Record* value = js::get(&record, name);
    return value != nullptr && value->is_string() ? value->get<std::string>() : std::string();
}

} // namespace revisor::wire
