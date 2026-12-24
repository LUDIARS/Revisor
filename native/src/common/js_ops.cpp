// Domain: node-semantics
#include "common/js_ops.hpp"

#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/numbers.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace revisor::js {

const Json* get(const Json* object, std::string_view key) {
    if (object == nullptr || !object->is_object()) return nullptr;
    auto it = object->find(std::string(key));
    return it == object->end() ? nullptr : &*it;
}

const Json* get_strict(const Json* object, std::string_view key, std::string_view expression) {
    if (nullish(object)) {
        throw_type_error("Cannot read properties of " + std::string(object == nullptr ? "undefined" : "null")
                         + " (reading '" + std::string(key) + "')");
    }
    (void)expression;
    return get(object, key);
}

bool truthy(const Json* value) {
    if (value == nullptr || value->is_null()) return false;
    if (value->is_boolean()) return value->get<bool>();
    if (value->is_number()) {
        const double n = value->get<double>();
        return n != 0 && !std::isnan(n);
    }
    if (value->is_string()) return !value->get_ref<const std::string&>().empty();
    return true;
}

bool is_string(const Json* value) { return value != nullptr && value->is_string(); }

bool is_number(const Json* value) { return value != nullptr && value->is_number(); }

bool equals(const Json* value, std::string_view text) {
    return is_string(value) && value->get_ref<const std::string&>() == text;
}

bool strict_equals(const Json* left, const Json* right) {
    if (left == nullptr || right == nullptr) return left == right;
    if (left->is_null() || right->is_null()) return left->is_null() && right->is_null();
    if (left->is_number() && right->is_number()) return left->get<double>() == right->get<double>();
    if (left->is_string() && right->is_string())
        return left->get_ref<const std::string&>() == right->get_ref<const std::string&>();
    if (left->is_boolean() && right->is_boolean()) return left->get<bool>() == right->get<bool>();
    return false;
}

std::string number_to_string(double value) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
    if (value == 0) return "0";
    std::string sign;
    if (value < 0) {
        sign = "-";
        value = -value;
    }
    char buffer[64];
    auto result = std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::scientific);
    const std::string text(buffer, result.ptr);
    const auto e = text.find('e');
    std::string digits;
    for (std::size_t i = 0; i < e; ++i)
        if (text[i] != '.') digits.push_back(text[i]);
    const int k = static_cast<int>(digits.size());
    const int n = parse_leading_integer<int>(std::string_view(text).substr(e + 1)).value_or(0) + 1;
    std::string out;
    if (k <= n && n <= 21) {
        out = digits + std::string(static_cast<std::size_t>(n - k), '0');
    } else if (0 < n && n <= 21) {
        out = digits.substr(0, static_cast<std::size_t>(n)) + "." + digits.substr(static_cast<std::size_t>(n));
    } else if (-6 < n && n <= 0) {
        out = "0." + std::string(static_cast<std::size_t>(-n), '0') + digits;
    } else {
        const int exponent = n - 1;
        out = digits.substr(0, 1);
        if (k > 1) out += "." + digits.substr(1);
        out += exponent < 0 ? "e-" : "e+";
        out += std::to_string(exponent < 0 ? -exponent : exponent);
    }
    return sign + out;
}

std::string to_string(const Json* value) {
    if (value == nullptr) return "undefined";
    if (value->is_null()) return "null";
    if (value->is_boolean()) return value->get<bool>() ? "true" : "false";
    if (value->is_number()) return number_to_string(value->get<double>());
    if (value->is_string()) return value->get<std::string>();
    if (value->is_array()) {
        std::string out;
        bool first = true;
        for (const Json& item : *value) {
            if (!first) out += ",";
            first = false;
            if (!item.is_null()) out += to_string(&item);
        }
        return out;
    }
    return "[object Object]";
}

namespace {

double string_to_number(const std::string& raw) {
    const std::string text = trim(raw);
    if (text.empty()) return 0;
    if (text == "Infinity" || text == "+Infinity") return std::numeric_limits<double>::infinity();
    if (text == "-Infinity") return -std::numeric_limits<double>::infinity();
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X' || text[1] == 'o' || text[1] == 'O'
                                              || text[1] == 'b' || text[1] == 'B')) {
        const int base = (text[1] == 'x' || text[1] == 'X') ? 16 : (text[1] == 'o' || text[1] == 'O') ? 8 : 2;
        double out = 0;
        for (std::size_t i = 2; i < text.size(); ++i) {
            const char c = text[i];
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit < 0 || digit >= base) return std::numeric_limits<double>::quiet_NaN();
            out = out * base + digit;
        }
        return out;
    }
    // StrDecimalLiteral: sign, digits, optional fraction, optional exponent; nothing else.
    std::size_t i = 0;
    if (text[i] == '+' || text[i] == '-') ++i;
    std::size_t mantissa = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i, ++mantissa;
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i, ++mantissa;
    }
    if (mantissa == 0) return std::numeric_limits<double>::quiet_NaN();
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        std::size_t exponent = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i, ++exponent;
        if (exponent == 0) return std::numeric_limits<double>::quiet_NaN();
    }
    if (i != text.size()) return std::numeric_limits<double>::quiet_NaN();
    return std::strtod(text.c_str(), nullptr);
}

} // namespace

double to_number(const Json* value) {
    if (value == nullptr) return std::numeric_limits<double>::quiet_NaN();
    if (value->is_null()) return 0;
    if (value->is_boolean()) return value->get<bool>() ? 1 : 0;
    if (value->is_number()) return value->get<double>();
    if (value->is_string()) return string_to_number(value->get<std::string>());
    return string_to_number(to_string(value));
}

double math_round(double value) {
    if (!std::isfinite(value) || value == 0) return value;
    const double floor = std::floor(value);
    const double rounded = value - floor >= 0.5 ? floor + 1 : floor;
    // Math.round(-0.4) is -0.
    return rounded == 0 && value < 0 ? -0.0 : rounded;
}

std::string join(const Json& array, std::string_view separator) {
    std::string out;
    bool first = true;
    for (const Json& item : array) {
        if (!first) out += separator;
        first = false;
        if (!item.is_null()) out += to_string(&item);
    }
    return out;
}

bool includes(const Json& array, const Json* value) {
    if (!array.is_array()) return false;
    for (const Json& item : array)
        if (strict_equals(&item, value)) return true;
    return false;
}

std::string slice_units(std::string_view utf8, std::size_t units) {
    std::wstring wide = to_units(utf8);
    if (wide.size() > units) wide.resize(units);
    return from_units(wide);
}

double math_min(double left, double right) {
    if (std::isnan(left) || std::isnan(right)) return std::numeric_limits<double>::quiet_NaN();
    if (left == right) return std::signbit(left) ? left : right;
    return left < right ? left : right;
}

double math_max(double left, double right) {
    if (std::isnan(left) || std::isnan(right)) return std::numeric_limits<double>::quiet_NaN();
    if (left == right) return std::signbit(left) ? right : left;
    return left > right ? left : right;
}

const Json* length_of(const Json* value, Json& storage) {
    if (value == nullptr) return nullptr;
    if (value->is_string()) {
        storage = static_cast<std::int64_t>(utf16_length(value->get<std::string>()));
        return &storage;
    }
    if (value->is_array()) {
        storage = static_cast<std::int64_t>(value->size());
        return &storage;
    }
    if (value->is_object()) return get(value, "length");
    return nullptr;
}

} // namespace revisor::js
