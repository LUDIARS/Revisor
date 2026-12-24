// Domain: review-gate
#include "common/js_value.hpp"
#include "logic/confidential_terms.hpp"
#include "logic/host_identifiers.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using namespace revisor::logic;
using lapilli::Json;

LAPILLI_TEST("host detectors find LAN addresses and full paths, not placeholders") {
    LAPILLI_CHECK(contains_private_ip("ssh admin@192.168.1.23"));
    LAPILLI_CHECK(contains_private_ip("100.64.0.1"));
    LAPILLI_CHECK(!contains_private_ip("192.168.1.0/24"));
    LAPILLI_CHECK(!contains_private_ip("8.8.8.8"));
    LAPILLI_CHECK(contains_local_path("C:\\Users\\someone\\repo"));
    LAPILLI_CHECK(!contains_local_path("C:\\Users\\<name>\\repo"));
    LAPILLI_CHECK(contains_local_path("/home/someone/x"));
    LAPILLI_CHECK(!contains_local_path("/home/${USER}/x"));
}

LAPILLI_TEST("paths under the workspace roots alone are excluded") {
    const auto roots = normalize_workspace_roots(Json::array({"D:\\Work\\Repos\\", "/home/someone/src"}), false);
    LAPILLI_CHECK_EQ(roots.at(0), std::string("d:/work/repos"));
    LAPILLI_CHECK(local_paths_all_under_roots("D:\\work\\repos\\Revisor\\x", roots));
    LAPILLI_CHECK(!local_paths_all_under_roots("D:\\work\\repos\\a and C:\\Users\\someone", roots));
    LAPILLI_CHECK_THROWS(normalize_workspace_roots(Json::array({"/home"}), false));
}

LAPILLI_TEST("word and token terms respect letter and number boundaries") {
    const ConfidentialTerm word{"w", "kzm", std::nullopt, std::string("word"), false};
    LAPILLI_CHECK(confidential_term_matches("the KZM build", word));
    LAPILLI_CHECK(!confidential_term_matches("AKZM", word));
    LAPILLI_CHECK(confidential_term_matches("KZM_1", word));
    const ConfidentialTerm token{"t", "kzm", std::nullopt, std::string("token"), false};
    LAPILLI_CHECK(!confidential_term_matches("KZM_1", token));
    const ConfidentialTerm cjk{"c", "火星基地", std::nullopt, std::string("word"), false};
    LAPILLI_CHECK(!confidential_term_matches("第二火星基地", cjk));
    LAPILLI_CHECK(confidential_term_matches("「火星基地」", cjk));
}

LAPILLI_TEST("term ids that are unsafe, repeated or leak a value get a fallback label") {
    const Json raw = Json::parse(R"({"keywords":[{"id":"ok","value":"Alpha"},{"id":"dup","value":"b1"},{"id":"dup","value":"b2"},
        {"id":"has-alpha","value":"c1"},"  ",{"value":"longest value"}]})");
    const auto terms = normalize_confidential_terms(raw);
    LAPILLI_CHECK_EQ(terms.size(), std::size_t(5));
    LAPILLI_CHECK_EQ(terms.front().value, std::string("longest value"));
    LAPILLI_CHECK_EQ(terms.at(1).id, std::string("ok"));
    LAPILLI_CHECK_EQ(terms.at(1).value, std::string("alpha"));
    LAPILLI_CHECK_EQ(terms.at(2).id, std::string("term:1"));
}

LAPILLI_TEST("added diff findings carry ids and redacted paths, never the value") {
    const std::vector<ConfidentialTerm> terms = {{"t1", "secretname", std::nullopt, std::nullopt, false}};
    ScanOptions options;
    options.detectors = {{"private-ip", "private-ip"}};
    const Json result = scan_added_diff_for_confidential_terms(
        Json("+++ b/docs/secretname.md\n@@ -0,0 +1,2 @@\n+SecretName at 10.0.0.7\n+fine\n"), terms, options);
    LAPILLI_CHECK_EQ(result["totalFindings"].get<int>(), 3);
    LAPILLI_CHECK_EQ(result["findings"][0]["path"].get<std::string>(), std::string("[redacted-path:1]"));
    LAPILLI_CHECK(lapilli::json::stringify(result).find("secretname") == std::string::npos);
    LAPILLI_CHECK_EQ(*confidential_terms_advisory(result),
                     std::string("公開できない語を含む追加差分: 3 箇所 / 1 ファイル ([redacted-path:1]) [種類: 語 2, private-ip 1]"));
}
