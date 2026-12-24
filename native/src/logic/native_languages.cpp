// Domain: review-gate
#include "logic/native_languages.hpp"

#include "common/js_regex.hpp"

#include <vector>

namespace revisor::logic {
namespace {

using js::JsRegex;

struct Row {
    JsRegex pattern;
    NativeLanguage language;
};

NativeLanguage make(std::string language, bool unit, std::string either = {}, bool platform = false, bool module = false,
                    bool fragment = false) {
    NativeLanguage row;
    row.language = std::move(language);
    row.either = std::move(either);
    row.unit = unit;
    row.platform = platform;
    row.module = module;
    row.fragment = fragment;
    return row;
}

const std::vector<Row>& rows() {
    static const std::vector<Row> table = [] {
        std::vector<Row> list;
        list.push_back({JsRegex(R"(\.c$)"), make("c", true)});
        list.push_back({JsRegex(R"(\.C$)"), make("c++", true, "c")});
        list.push_back({JsRegex(R"(\.(?:cc|cpp|cxx|c\+\+)$)", "i"), make("c++", true)});
        list.push_back({JsRegex(R"(\.(?:cppm|ixx|mpp|ccm|cxxm|c\+\+m)$)", "i"), make("c++", true, {}, false, true)});
        list.push_back({JsRegex(R"(\.m$)"), make("objective-c", true, {}, true)});
        list.push_back({JsRegex(R"(\.M$)"), make("objective-c++", true, "objective-c", true)});
        list.push_back({JsRegex(R"(\.mm$)", "i"), make("objective-c++", true, {}, true)});
        list.push_back({JsRegex(R"(\.(?:h|hh|hpp|hxx|h\+\+|inl|ipp|tpp|tcc)$)", "i"), make("header", false)});
        list.push_back({JsRegex(R"(\.(?:inc|def)$)", "i"), make("header", false, {}, false, false, true)});
        return list;
    }();
    return table;
}

} // namespace

std::optional<NativeLanguage> native_language(std::string_view file) {
    for (const Row& row : rows())
        if (row.pattern.test(file)) return row.language;
    return std::nullopt;
}

bool is_native_source(std::string_view file) { return native_language(file).has_value(); }
bool is_translation_unit(std::string_view file) {
    const auto row = native_language(file);
    return row && row->unit;
}
bool is_native_fragment(std::string_view file) {
    const auto row = native_language(file);
    return row && row->fragment;
}
bool is_native_header(std::string_view file) {
    const auto row = native_language(file);
    return row && !row->unit && !is_native_fragment(file);
}
bool is_platform_unit(std::string_view file) {
    const auto row = native_language(file);
    return row && row->platform;
}
bool is_module_unit(std::string_view file) {
    const auto row = native_language(file);
    return row && row->module;
}
bool is_script_source(std::string_view file) {
    static const JsRegex script(R"(\.(?:js|jsx|mjs|cjs|ts|tsx)$)", "i");
    return script.test(file);
}
bool is_policy_source(std::string_view file) {
    return (is_native_source(file) && !is_native_fragment(file)) || is_script_source(file);
}

} // namespace revisor::logic
