// Domain: review-gate
// Port of src/praesidium/languages.mjs: which files are native (C, C++, Objective-C) or script sources.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace revisor::logic {

struct NativeLanguage {
    std::string language;
    /** The C-family language of `.C` / `.M` ("c" / "objective-c"), empty otherwise. */
    std::string either;
    bool unit = false;
    bool module = false;
    bool platform = false;
    bool fragment = false;
};

/** nativeLanguage(file): the first matching row, or nullopt. */
std::optional<NativeLanguage> native_language(std::string_view file);
bool is_native_source(std::string_view file);
bool is_translation_unit(std::string_view file);
bool is_native_header(std::string_view file);
bool is_native_fragment(std::string_view file);
bool is_platform_unit(std::string_view file);
bool is_module_unit(std::string_view file);
bool is_script_source(std::string_view file);
bool is_policy_source(std::string_view file);

} // namespace revisor::logic
