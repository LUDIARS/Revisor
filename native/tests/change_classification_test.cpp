// Domain: review-gate
#include "logic/change_classification.hpp"
#include "logic/native_languages.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using namespace revisor::logic;

LAPILLI_TEST("classifyPath follows the rule order") {
    LAPILLI_CHECK_EQ(classify_path("CMakeLists.txt"), std::string("infra"));
    LAPILLI_CHECK_EQ(classify_path("docs/readme.md"), std::string("docs"));
    LAPILLI_CHECK_EQ(classify_path("package-lock.json"), std::string("generated"));
    LAPILLI_CHECK_EQ(classify_path("build/single_file_libs/zstd.c"), std::string("code"));
    LAPILLI_CHECK_EQ(classify_path("build/combine.sh"), std::string("infra"));
    LAPILLI_CHECK_EQ(classify_path("test/a.mjs"), std::string("test"));
    LAPILLI_CHECK_EQ(classify_path("requirements-dev.txt"), std::string("config"));
    LAPILLI_CHECK_EQ(classify_path("spec/domains.yaml"), std::string("docs"));
    LAPILLI_CHECK_EQ(classify_path("third_party/x.zip"), std::string("config"));
    LAPILLI_CHECK_EQ(classify_path("img/logo.png"), std::string("asset"));
    LAPILLI_CHECK_EQ(classify_path("src/server.mjs"), std::string("code"));
}

LAPILLI_TEST("native languages") {
    LAPILLI_CHECK(is_translation_unit("a.C"));
    LAPILLI_CHECK_EQ(native_language("a.C")->either, std::string("c"));
    LAPILLI_CHECK(is_module_unit("m.IXX"));
    LAPILLI_CHECK(is_native_fragment("x.inc"));
    LAPILLI_CHECK(!is_native_header("x.inc"));
    LAPILLI_CHECK(is_native_header("x.hpp"));
    LAPILLI_CHECK(!is_native_source("x.js"));
    LAPILLI_CHECK(is_policy_source("x.js"));
}

LAPILLI_TEST("classifyChange profile") {
    const auto profile = classify_change({"src/main.cpp", "README.md", "tests/main.cpp"}, "+++ b/x\n+a\n-b\n---- rule\n", {});
    LAPILLI_CHECK_EQ(profile["changedFiles"].get<int>(), 3);
    LAPILLI_CHECK_EQ(profile["added"].get<int>(), 1);
    LAPILLI_CHECK_EQ(profile["removed"].get<int>(), 2);
    LAPILLI_CHECK(profile["nativeSources"].get<bool>());
    LAPILLI_CHECK(profile["touchesTests"].get<bool>());
    LAPILLI_CHECK_EQ(profile["runtimeSurfaces"].size(), std::size_t(1));
    LAPILLI_CHECK_EQ(profile["files"][2]["runtimeSurfaces"].size(), std::size_t(0));
}

LAPILLI_TEST("dependency-only and docs/config-only") {
    LAPILLI_CHECK(is_dependency_only_change({"package.json", "lib/lapilli"}, {"lib/lapilli"}));
    LAPILLI_CHECK(!is_dependency_only_change({}, {}));
    LAPILLI_CHECK(is_docs_or_config_only_change({"excubitor.catalog.yaml", "README.md"}));
    LAPILLI_CHECK(!is_docs_or_config_only_change({".github/workflows/ci.yml"}));
    LAPILLI_CHECK(!is_docs_or_config_only_change({"package.json"}));
}
