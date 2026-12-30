// Domain: review-gate
#include "logic/change_classification.hpp"

#include "common/js_regex.hpp"
#include "logic/native_languages.hpp"

#include "lapilli/text.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <set>

namespace revisor::logic {
namespace {

using js::JsRegex;

const JsRegex& re(const char* source, const char* flags = "i") {
    // Interned by source: every pattern below is a literal, so the address is stable.
    static std::mutex mutex;
    static std::vector<std::pair<std::string, std::unique_ptr<JsRegex>>> cache;
    const std::lock_guard<std::mutex> lock(mutex);
    for (auto& entry : cache)
        if (entry.first == std::string(source) + "/" + flags) return *entry.second;
    cache.emplace_back(std::string(source) + "/" + flags, std::make_unique<JsRegex>(source, flags));
    return *cache.back().second;
}

const char* const DOC_FILE = R"(\.(md|markdown|mdx|txt|adoc|rst)$)";
const char* const BUILD_DEFINITION =
    R"(^(?!(?:.*\/)?node_modules\/)(?:.*\/)?(?:CMakeLists\.txt|[^/]+\.cmake(?:\.in)?|meson\.build|meson_options\.txt|meson\.options|[^/]+\.(?:vcxproj|vcproj|sln|props|targets|gn|gni|bzl|mk|make)|BUILD(?:\.bazel)?|MODULE\.bazel|WORKSPACE(?:\.bazel)?|xmake\.lua|GNUmakefile|Makefile)$)";
const char* const NODE_MODULES = R"((?:^|\/)node_modules\/)";
const char* const BUILD_TREE = R"((?:^|\/)(?:build|out|dist)\/)";
const char* const BUILD_SCRIPT = R"([^/]\.(?:sh|bat|cmd|ps1|py|rc)$)";
const char* const MANIFEST_TEXT =
    R"((?:^|\/)(?:(?:(?:test|tests|dev|doc|docs|build|ci|lint)[-_])?(?:requirements|constraints)[^/]*\.txt|requirements\/[^/]+\.txt|conanfile\.txt)$)";
const char* const VENDOR_DIRECTORY = R"((?:^|\/)(?:(?:third|3rd)[_-]?party|vendor|external|extern|deps)\/)";
const char* const ARCHIVE = R"(\.(?:zip|tar|gz|tgz|xz|bz2|7z)$)";
const char* const CONFIG_FILE =
    R"((?:^|\/)(?:\.env\.(?:example|sample|template)|\.editorconfig|\.gitignore|\.gitattributes|\.gitmodules|\.npmrc|\.nvmrc|\.dockerignore|\.eslintignore|\.prettierignore)$|\.(?:ya?ml|json|jsonl|jsonc|json5|toml|ini|cfg|conf|properties)$)";
const char* const DEPENDENCY_MANIFEST =
    R"((?:^|\/)(?:package\.json|package-lock\.json|npm-shrinkwrap\.json|yarn\.lock|pnpm-lock\.ya?ml|Cargo\.(?:toml|lock)|poetry\.lock|pyproject\.toml|Gemfile(?:\.lock)?|composer\.(?:json|lock)|go\.(?:mod|sum)|vcpkg\.json|vcpkg-configuration\.json|conan\.lock)$)";
const char* const EXECUTABLE_CONFIG =
    R"((?:^|\/)(?:\.github\/workflows|\.circleci|\.gitlab)\/|(?:^|\/)(?:\.gitlab-ci|docker-compose[^/]*|azure-pipelines[^/]*|cloudbuild)\.ya?ml$|(?:^|\/)CMake(?:User)?Presets\.json$)";
const char* const SPEC_DIRECTORY = R"((?:^|\/)(?:spec|\.anatomia)\/)";
const char* const DECLARATION_EXTENSION = R"(\.(?:json|jsonl|jsonc|json5|ya?ml|toml)$)";
const char* const GENERATED =
    R"((?:^|\/)(?:dist|build|out|coverage|node_modules)\/|^report\/|(?:^|\/)(?:package-lock\.json|npm-shrinkwrap\.json|yarn\.lock|pnpm-lock\.yaml|Cargo\.lock|poetry\.lock)$|\.min\.(?:js|css)$)";
const char* const TEST = R"((?:^|\/)(?:test|tests|__tests__|__mocks__)\/|\.(?:test|spec)\.[cm]?[jt]sx?$|_test\.(?:py|go|rb)$)";
const char* const INFRA =
    R"((?:^|\/)(?:\.github\/workflows|migrations?|deploy|infra|terraform|charts?)\/|(?:^|\/)(?:Dockerfile|docker-compose[^/]*\.ya?ml|Makefile)$|\.(?:tf|tfvars|sql|ps1|sh|bat|cmd)$)";
const char* const ASSET =
    R"(\.(?:png|jpe?g|gif|webp|avif|svg|ico|mp3|wav|ogg|mp4|webm|ttf|otf|woff2?|glb|gltf|fbx|psd|blend|zip|tar|gz|7z)$)";
const char* const CONFIG =
    R"((?:^|\/)\.[^/]+$|(?:^|\/)(?:package\.json|tsconfig[^/]*\.json|jsconfig\.json)$|\.(?:json|jsonl|ya?ml|toml|ini|cfg|properties|lock)$)";
const char* const SPEC_FILE = R"((?:^|\/)spec\/)";

bool test(const char* pattern, std::string_view path) { return re(pattern).test(path); }

bool build_tree_script(std::string_view p) { return test(BUILD_SCRIPT, p) && test(BUILD_TREE, p) && !test(NODE_MODULES, p); }
bool vendored_archive(std::string_view p) { return test(ARCHIVE, p) && test(VENDOR_DIRECTORY, p); }
bool spec_declaration_file(std::string_view p) { return test(SPEC_DIRECTORY, p) && test(DECLARATION_EXTENSION, p); }
bool is_documentation_file(std::string_view p) { return test(DOC_FILE, p) && !test(BUILD_DEFINITION, p) && !test(MANIFEST_TEXT, p); }
bool is_dependency_manifest(std::string_view p) { return test(DEPENDENCY_MANIFEST, p) || test(MANIFEST_TEXT, p); }

struct KindRule {
    const char* kind;
    std::function<bool(std::string_view)> matches;
};

const std::vector<KindRule>& kind_rules() {
    static const std::vector<KindRule> rules = {
        {"infra", [](std::string_view p) { return test(BUILD_DEFINITION, p); }},
        {"infra", build_tree_script},
        {"generated", [](std::string_view p) { return test(GENERATED, p); }},
        {"test", [](std::string_view p) { return test(TEST, p); }},
        {"config", [](std::string_view p) { return test(MANIFEST_TEXT, p); }},
        {"docs", [](std::string_view p) { return test(DOC_FILE, p); }},
        {"docs", spec_declaration_file},
        {"infra", [](std::string_view p) { return test(INFRA, p); }},
        {"config", vendored_archive},
        {"asset", [](std::string_view p) { return test(ASSET, p); }},
        {"config", [](std::string_view p) { return test(CONFIG, p); }},
    };
    return rules;
}

struct SurfaceRule {
    const char* surface;
    const char* pattern;
    const char* exclude;
};

const std::vector<SurfaceRule>& surface_rules() {
    static const std::vector<SurfaceRule> rules = {
        {"migration", R"((?:^|\/)migrations?\/|\.sql$|(?:^|\/)schema\.(?:prisma|sql|graphql)$)", nullptr},
        {"entrypoint", R"((?:^|\/)(?:server|main|app|cli|index|bootstrap|worker-entry)\.[cm]?[jt]sx?$|(?:^|\/)bin\/)", nullptr},
        {"entrypoint",
         R"(^(?!(?:.*\/)?(?:test|tests|__tests__|__mocks__|unittests?|testing)\/)(?:.*\/)?(?:(?:(?!(?:[^/]*_)?(?:test|unittest|gtest|gmock|benchmark|catch|doctest)_main\.)[^/]*_)?main\.(?:c|cc|cpp|cxx|c\+\+|m|mm)|(?:server|app|cli|bootstrap)\.(?:c|cc|cpp|cxx|c\+\+|m|mm)|(?=[^/]*(?:WinMain|DllMain))[^/]*\.(?:c|cc|cpp|cxx)|[^/]+\.(?:entitlements|manifest)|Info\.plist(?:\.in)?)$)",
         R"((?:^|\/)[^/]+Tests\/)"},
        {"ui", R"((?:^|\/)ui-[^/]+\.[cm]?[jt]sx?$|(?:^|\/)(?:ui|views?|pages?|components?|screens?)\/|\.(?:html|css|scss|vue|svelte)$)", nullptr},
        {"infra", R"((?:^|\/)(?:\.github\/workflows|deploy|infra|terraform|charts?)\/|(?:^|\/)(?:Dockerfile|docker-compose[^/]*\.ya?ml)$|\.(?:tf|ps1|sh)$)", nullptr},
    };
    return rules;
}

std::vector<std::string> runtime_surfaces_of(std::string_view path) {
    std::vector<std::string> surfaces;
    for (const SurfaceRule& rule : surface_rules()) {
        if (!test(rule.pattern, path)) continue;
        if (rule.exclude && re(rule.exclude, "").test(path)) continue;
        if (std::find(surfaces.begin(), surfaces.end(), rule.surface) == surfaces.end()) surfaces.emplace_back(rule.surface);
    }
    return surfaces;
}

const JsRegex& diff_file_header() {
    static const JsRegex header(R"(^(?:\+\+\+|---) )");
    return header;
}

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

} // namespace

const std::vector<std::string>& change_kinds() {
    static const std::vector<std::string> kinds = {"code", "docs", "test", "config", "infra", "asset", "generated"};
    return kinds;
}

std::string classify_path(std::string_view path) {
    static const JsRegex node_modules_cs(R"((?:^|\/)node_modules\/)");
    for (const KindRule& rule : kind_rules()) {
        if (std::string_view(rule.kind) == "generated" && is_native_source(path) && !node_modules_cs.test(path)) continue;
        if (rule.matches(path)) return rule.kind;
    }
    return "code";
}

DiffLineStats diff_line_stats(std::string_view unified_diff) {
    DiffLineStats stats;
    for (const std::string& line : js::split_lines(unified_diff)) {
        if (diff_file_header().test(line)) continue;
        if (lapilli::text::starts_with(line, "+")) ++stats.added;
        else if (lapilli::text::starts_with(line, "-")) ++stats.removed;
    }
    return stats;
}

bool is_docs_only_change(const std::vector<std::string>& changed_paths) {
    return !changed_paths.empty() && std::all_of(changed_paths.begin(), changed_paths.end(), [](const std::string& p) {
        return is_documentation_file(p) || classify_path(p) == "docs";
    });
}

bool is_docs_or_config_only_change(const std::vector<std::string>& changed_paths) {
    return !changed_paths.empty() && std::all_of(changed_paths.begin(), changed_paths.end(), [](const std::string& p) {
        return !is_dependency_manifest(p) && !test(EXECUTABLE_CONFIG, p) && (is_documentation_file(p) || test(CONFIG_FILE, p));
    });
}

bool is_dependency_only_change(const std::vector<std::string>& changed_paths, const std::vector<std::string>& gitlink_paths) {
    return !changed_paths.empty() && std::all_of(changed_paths.begin(), changed_paths.end(), [&](const std::string& p) {
        return is_dependency_manifest(p) || contains(gitlink_paths, p);
    });
}

Json classify_change(const std::vector<std::string>& changed_paths, std::string_view unified_diff,
                     const std::vector<std::string>& gitlink_paths) {
    Json files = Json::array();
    Json counts = Json::object();
    std::vector<std::string> all_surfaces;
    for (const std::string& path : changed_paths) {
        const bool gitlink = contains(gitlink_paths, path);
        const std::string kind = gitlink ? std::string("config") : classify_path(path);
        Json surfaces = Json::array();
        if (kind != "generated" && !gitlink) {
            for (const std::string& surface : runtime_surfaces_of(path)) {
                surfaces.push_back(surface);
                if (!contains(all_surfaces, surface)) all_surfaces.push_back(surface);
            }
        }
        Json file = Json::object();
        file["path"] = path;
        file["kind"] = kind;
        file["runtimeSurfaces"] = std::move(surfaces);
        files.push_back(std::move(file));
        counts[kind] = (counts.contains(kind) ? counts[kind].get<long long>() : 0) + 1;
    }
    Json kinds = Json::array();
    for (const std::string& kind : change_kinds())
        if (counts.contains(kind)) kinds.push_back(kind);
    const DiffLineStats stats = diff_line_stats(unified_diff);
    const bool docs_only = is_docs_only_change(changed_paths);

    Json result = Json::object();
    const auto file_count = files.size();
    result["files"] = std::move(files);
    result["kinds"] = std::move(kinds);
    const long long code_count = counts.contains("code") ? counts["code"].get<long long>() : 0;
    const long long test_count = counts.contains("test") ? counts["test"].get<long long>() : 0;
    result["counts"] = std::move(counts);
    result["changedFiles"] = file_count;
    result["added"] = stats.added;
    result["removed"] = stats.removed;
    result["changedLines"] = stats.changed_lines();
    result["docsOnly"] = docs_only;
    result["docsOrConfigOnly"] = is_docs_or_config_only_change(changed_paths);
    result["dependencyOnly"] = is_dependency_only_change(changed_paths, gitlink_paths);
    result["codeDomainRequired"] = code_count > 0;
    result["touchesSpec"] = std::any_of(changed_paths.begin(), changed_paths.end(), [](const std::string& p) { return test(SPEC_FILE, p); });
    result["nativeSources"] = std::any_of(changed_paths.begin(), changed_paths.end(), [](const std::string& p) { return is_native_source(p); });
    result["touchesTests"] = test_count > 0;
    Json surfaces = Json::array();
    if (!docs_only)
        for (const std::string& s : all_surfaces) surfaces.push_back(s);
    result["runtimeSurfaces"] = std::move(surfaces);
    return result;
}

} // namespace revisor::logic
