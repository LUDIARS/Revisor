#include "tools/eval.hpp"

#include "common/js_value.hpp"
#include "logic/change_classification.hpp"
#include "logic/host_policy.hpp"
#include "logic/leak_exclusions.hpp"
#include "logic/leakage.hpp"
#include "logic/native_languages.hpp"

#include <functional>
#include <map>

namespace revisor::tools {
namespace {

using lapilli::Json;
using Handler = std::function<Json(const Json&)>;

const Json& arg(const Json& args, std::size_t index) {
    static const Json undefined;  // null stands for undefined
    return index < args.size() ? args[index] : undefined;
}

bool present(const Json& args, std::size_t index) { return index < args.size() && !args[index].is_null(); }

std::string string_arg(const Json& value, const char* what) {
    if (!value.is_string()) js::throw_type_error(std::string(what) + " must be a string in revisor-native eval.");
    return value.get<std::string>();
}

std::vector<std::string> string_list(const Json& value, const char* what) {
    if (!value.is_array()) js::throw_type_error(std::string(what) + " must be an array of strings in revisor-native eval.");
    std::vector<std::string> list;
    for (const Json& item : value) list.push_back(string_arg(item, what));
    return list;
}

Json language_row(const std::optional<logic::NativeLanguage>& row) {
    if (!row) return nullptr;
    // The Node row object without its pattern, keys in the order the table writes them.
    Json out = Json::object();
    out["language"] = row->language;
    if (!row->either.empty()) out["either"] = row->either;
    out["unit"] = row->unit;
    if (row->module) out["module"] = true;
    if (row->platform) out["platform"] = true;
    if (row->fragment) out["fragment"] = true;
    return out;
}

Json strings(const std::vector<std::string>& list) {
    Json out = Json::array();
    for (const auto& s : list) out.push_back(s);
    return out;
}

const std::map<std::string, Handler>& handlers() {
    static const std::map<std::string, Handler> table = {
        // ---- leakage.mjs
        {"leakage.redactSecretLines",
         [](const Json& a) -> Json {
             const Json& text = arg(a, 0);
             return text.is_string() ? Json(logic::redact_secret_lines(text.get<std::string>())) : Json("");
         }},
        {"leakage.scanTextForLeaks",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_string()) js::throw_type_error("Leakage scan requires text.");
             const std::string path = present(a, 1) ? string_arg(arg(a, 1), "path") : std::string("metadata");
             return logic::scan_text_for_leaks(arg(a, 0).get<std::string>(), path);
         }},
        {"leakage.scanAddedDiffForLeaks",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_string()) js::throw_type_error("Leakage scan requires a unified diff string.");
             return logic::scan_added_diff_for_leaks(arg(a, 0).get<std::string>());
         }},
        // ---- leak-exclusions.mjs (path rules)
        {"leak-exclusions.isGeneratedReportPath",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_generated_report_path(arg(a, 0).get<std::string>()); }},
        {"leak-exclusions.isTestPath",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_test_path(arg(a, 0).get<std::string>()); }},
        // ---- praesidium/languages.mjs
        {"languages.nativeLanguage",
         [](const Json& a) -> Json {
             return arg(a, 0).is_string() ? language_row(logic::native_language(arg(a, 0).get<std::string>())) : Json(nullptr);
         }},
        {"languages.isNativeSource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_source(arg(a, 0).get<std::string>()); }},
        {"languages.isTranslationUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_translation_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isNativeHeader", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_header(arg(a, 0).get<std::string>()); }},
        {"languages.isNativeFragment", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_native_fragment(arg(a, 0).get<std::string>()); }},
        {"languages.isPlatformUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_platform_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isModuleUnit", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_module_unit(arg(a, 0).get<std::string>()); }},
        {"languages.isScriptSource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_script_source(arg(a, 0).get<std::string>()); }},
        {"languages.isPolicySource", [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_policy_source(arg(a, 0).get<std::string>()); }},
        // ---- change-classification.mjs
        {"change-classification.classifyPath",
         [](const Json& a) -> Json { return logic::classify_path(string_arg(arg(a, 0), "path")); }},
        {"change-classification.diffLineStats",
         [](const Json& a) -> Json {
             Json out = Json::object();
             const auto stats = arg(a, 0).is_string() ? logic::diff_line_stats(arg(a, 0).get<std::string>()) : logic::DiffLineStats{};
             out["added"] = stats.added;
             out["removed"] = stats.removed;
             out["changedLines"] = stats.changed_lines();
             return out;
         }},
        {"change-classification.isDocsOnlyChange",
         [](const Json& a) -> Json { return logic::is_docs_only_change(string_list(arg(a, 0), "changedPaths")); }},
        {"change-classification.isDocsOrConfigOnlyChange",
         [](const Json& a) -> Json { return logic::is_docs_or_config_only_change(string_list(arg(a, 0), "changedPaths")); }},
        {"change-classification.isDependencyOnlyChange",
         [](const Json& a) -> Json {
             const auto gitlinks = present(a, 1) ? string_list(arg(a, 1), "gitlinkPaths") : std::vector<std::string>{};
             return logic::is_dependency_only_change(string_list(arg(a, 0), "changedPaths"), gitlinks);
         }},
        {"change-classification.classifyChange",
         [](const Json& a) -> Json {
             const Json options = present(a, 0) ? arg(a, 0) : Json::object();
             if (!options.is_object()) js::throw_type_error("classifyChange takes an options object.");
             const auto field = [&](const char* key) { return options.contains(key) && !options[key].is_null(); };
             const auto paths = field("changedPaths") ? string_list(options["changedPaths"], "changedPaths") : std::vector<std::string>{};
             const auto gitlinks = field("gitlinkPaths") ? string_list(options["gitlinkPaths"], "gitlinkPaths") : std::vector<std::string>{};
             std::string diff;
             if (field("unifiedDiff") && options["unifiedDiff"].is_string()) diff = options["unifiedDiff"].get<std::string>();
             return logic::classify_change(paths, diff, gitlinks);
         }},
        // ---- host-policy.mjs
        {"host-policy.isLoopbackHost",
         [](const Json& a) -> Json { return arg(a, 0).is_string() && logic::is_loopback_host(arg(a, 0).get<std::string>()); }},
        {"host-policy.isLoopbackAddress",
         [](const Json& a) -> Json {
             const Json& v = arg(a, 0);
             if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) return true;
             return v.is_string() && logic::is_loopback_address(v.get<std::string>());
         }},
        {"host-policy.normalizeAllowedHosts",
         [](const Json& a) -> Json {
             if (!arg(a, 0).is_array()) js::throw_type_error("Allowed hosts must be an array.");
             return strings(logic::normalize_allowed_hosts(string_list(arg(a, 0), "allowed host")));
         }},
        {"host-policy.isAllowedHost",
         [](const Json& a) -> Json {
             const auto allowed = present(a, 1) ? string_list(arg(a, 1), "allowedHosts") : std::vector<std::string>{};
             return arg(a, 0).is_string() ? logic::is_allowed_host(arg(a, 0).get<std::string>(), allowed)
                                          : logic::is_allowed_host("", allowed);
         }},
    };
    return table;
}

} // namespace

Json eval_call(const std::string& fn, const Json& args) {
    const auto& table = handlers();
    const auto it = table.find(fn);
    if (it == table.end()) throw js::ThrownError("Error", "revisor-native eval: unknown function " + fn);
    return it->second(args.is_array() ? args : Json::array());
}

Json eval_batch(const Json& calls) {
    if (!calls.is_array()) throw js::ThrownError("Error", "revisor-native eval: input must be a JSON array of calls");
    Json results = Json::array();
    for (const Json& call : calls) {
        Json result = Json::object();
        try {
            if (!call.is_object() || !call.contains("fn") || !call["fn"].is_string())
                throw js::ThrownError("Error", "revisor-native eval: a call needs a string fn");
            Json value = eval_call(call["fn"].get<std::string>(), call.contains("args") ? call["args"] : Json::array());
            result["ok"] = true;
            result["value"] = std::move(value);
        } catch (const js::ThrownError& error) {
            result["ok"] = false;
            result["error"] = Json{{"name", error.name()}, {"message", error.what()}};
        } catch (const std::exception& error) {
            // Not something the Node function throws: a port bug or unsupported input.
            result["ok"] = false;
            result["error"] = Json{{"name", "InternalError"}, {"message", error.what()}};
        }
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<std::string> eval_functions() {
    std::vector<std::string> names;
    for (const auto& [name, handler] : handlers()) names.push_back(name);
    return names;
}

} // namespace revisor::tools
