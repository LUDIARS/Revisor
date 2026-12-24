// Domain: node-semantics
#include "common/js_json.hpp"

#include "common/js_string.hpp"
#include "common/js_value.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace revisor::js {

Json parse_json(std::string_view text) {
    try {
        Json value = Json::parse(text.begin(), text.end());
        order_object_keys(value);
        return value;
    } catch (const Json::parse_error& error) {
        const std::size_t position = error.byte > 0 ? error.byte - 1 : 0;
        throw ThrownError("SyntaxError", position >= text.size()
                                             ? std::string("Unexpected end of JSON input")
                                             : "Unexpected token in JSON at position " + std::to_string(position));
    } catch (const Json::exception& error) {
        throw ThrownError("SyntaxError", std::string("Invalid JSON: ") + error.what());
    }
}

void order_object_keys(Json& value) {
    if (value.is_array()) {
        for (Json& item : value) order_object_keys(item);
        return;
    }
    if (!value.is_object()) return;
    bool any_index = false;
    for (auto& [key, item] : value.items()) {
        order_object_keys(item);
        if (is_array_index(key)) any_index = true;
    }
    if (!any_index) return;
    std::vector<std::pair<std::string, Json>> indexed;
    std::vector<std::pair<std::string, Json>> named;
    for (auto& [key, item] : value.items())
        (is_array_index(key) ? indexed : named).emplace_back(key, std::move(item));
    std::stable_sort(indexed.begin(), indexed.end(),
                     [](const auto& a, const auto& b) { return std::stoull(a.first) < std::stoull(b.first); });
    Json rebuilt = Json::object();
    for (auto& [key, item] : indexed) rebuilt[key] = std::move(item);
    for (auto& [key, item] : named) rebuilt[key] = std::move(item);
    value = std::move(rebuilt);
}

namespace {

void assign_key(Json& target, const std::string& key, const Json& item) {
    if (!is_array_index(key) || target.contains(key)) {
        target[key] = item;
        return;
    }
    // A new array-index key goes before the named keys, in ascending order.
    Json rebuilt = Json::object();
    bool placed = false;
    for (auto& [existing, value] : target.items()) {
        if (!placed && (!is_array_index(existing) || std::stoull(existing) > std::stoull(key))) {
            rebuilt[key] = item;
            placed = true;
        }
        rebuilt[existing] = std::move(value);
    }
    if (!placed) rebuilt[key] = item;
    target = std::move(rebuilt);
}

} // namespace

void spread_into(Json& target, const Json& source) {
    if (!target.is_object()) target = Json::object();
    if (source.is_object()) {
        for (auto it = source.begin(); it != source.end(); ++it) assign_key(target, it.key(), it.value());
    } else if (source.is_array()) {
        for (std::size_t index = 0; index < source.size(); ++index)
            assign_key(target, std::to_string(index), source[index]);
    } else if (source.is_string()) {
        // Spreading a string gives one key per UTF-16 unit; per code point is close enough for the
        // BMP and the stores never spread strings.
        std::size_t index = 0;
        for (char32_t cp : code_points(source.get_ref<const std::string&>())) {
            std::string unit;
            if (cp < 0x80) unit.push_back(static_cast<char>(cp));
            else if (cp < 0x800) {
                unit.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                unit.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                unit.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                unit.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                unit.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                unit.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                unit.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                unit.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                unit.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            assign_key(target, std::to_string(index++), Json(unit));
        }
    }
}

Json spread_copy(const Json& value) {
    Json out = Json::object();
    spread_into(out, value);
    return out;
}

bool has_own(const Json& object, std::string_view key) {
    return object.is_object() && object.contains(std::string(key));
}

void erase_key(Json& object, std::string_view key) {
    if (object.is_object()) object.erase(std::string(key));
}

namespace {

// ICU root collation of printable ASCII, lowest first (case pairs share a primary weight).
constexpr std::string_view kAsciiOrder =
    " _-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$0123456789aAbBcCdDeEfFgGhHiIjJkKlLmMnNoOpPqQrRsStTuUvVwWxXyYzZ";

struct Weight {
    std::uint32_t primary;
    int tertiary; // 0 lower / no case, 1 upper
};

const std::array<int, 128>& ascii_primary() {
    static const std::array<int, 128> table = [] {
        std::array<int, 128> out{};
        out.fill(-1);
        int weight = 1;
        for (std::size_t i = 0; i < kAsciiOrder.size(); ++i) {
            const auto c = static_cast<unsigned char>(kAsciiOrder[i]);
            const bool upper = c >= 'A' && c <= 'Z';
            if (upper) out[c] = out[static_cast<unsigned char>(c + 32)];
            else out[c] = weight++;
        }
        return out;
    }();
    return table;
}

std::vector<Weight> weights(std::string_view text) {
    std::vector<Weight> out;
    for (char32_t cp : code_points(text)) {
        if (cp < 0x80) {
            const int primary = ascii_primary()[cp];
            if (primary < 0) continue; // control characters are ignorable
            out.push_back({static_cast<std::uint32_t>(primary), cp >= 'A' && cp <= 'Z' ? 1 : 0});
        } else {
            out.push_back({0x1000u + static_cast<std::uint32_t>(cp), 0});
        }
    }
    return out;
}

} // namespace

int locale_compare(std::string_view left, std::string_view right) {
    const auto a = weights(left);
    const auto b = weights(right);
    const std::size_t shared = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < shared; ++i) {
        if (a[i].primary != b[i].primary) return a[i].primary < b[i].primary ? -1 : 1;
    }
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    for (std::size_t i = 0; i < shared; ++i) {
        if (a[i].tertiary != b[i].tertiary) return a[i].tertiary < b[i].tertiary ? -1 : 1;
    }
    return 0;
}

} // namespace revisor::js
