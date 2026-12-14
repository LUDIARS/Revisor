#include "logic/leak_exclusions.hpp"

#include "common/js_regex.hpp"

#include <string>

namespace revisor::logic {
namespace {

std::string normalize_repo_path(std::string_view path) {
    std::string out(path);
    for (char& c : out)
        if (c == '\\') c = '/';
    return out;
}

} // namespace

bool is_generated_report_path(std::string_view path) {
    static const js::JsRegex generated(R"((^|\/)report\/|\.html?$|\.html\.json$)", "i");
    return generated.test(normalize_repo_path(path));
}

bool is_test_path(std::string_view path) {
    static const js::JsRegex test_dir(R"((^|\/)(tests?|__tests__|fixtures?)\/)", "i");
    static const js::JsRegex test_file(R"(\.(test|spec)\.[a-z0-9]+$)", "i");
    const std::string normalized = normalize_repo_path(path);
    return test_dir.test(normalized) || test_file.test(normalized);
}

} // namespace revisor::logic
