// Domain: review-gate
#include "logic/leakage.hpp"
#include "logic/leak_exclusions.hpp"

#include "lapilli/test/check.hpp"

#include <string>

using namespace revisor::logic;

LAPILLI_TEST("content rules and embedded credentials") {
    LAPILLI_CHECK_EQ(leak_rules_for_line("ghp_" + std::string(24, 'a')).at(0), std::string("github-token"));
    LAPILLI_CHECK_EQ(leak_rules_for_line("key = AKIA" + std::string(16, '0')).at(0), std::string("aws-access-key"));
    const std::string assignment = "password: \"Zx9!" + std::string(14, 'a') + "\"";
    LAPILLI_CHECK_EQ(leak_rules_for_line(assignment).at(0), std::string("embedded-credential"));
    LAPILLI_CHECK(leak_rules_for_line(R"(password: "your-password-goes-here-1234")").empty());
    LAPILLI_CHECK(leak_rules_for_line("nothing to see").empty());
}

LAPILLI_TEST("redactSecretLines replaces only the lines that carry a secret") {
    const std::string text = "keep\nxoxb-1234567890abc\nalso";
    LAPILLI_CHECK_EQ(redact_secret_lines(text), std::string("keep\n[redacted: slack-token]\nalso"));
}

LAPILLI_TEST("scanAddedDiffForLeaks counts added lines and flags sensitive files once") {
    const std::string diff =
        "diff --git a/.env b/.env\n"
        "--- /dev/null\n"
        "+++ b/.env\n"
        "@@ -0,0 +1,2 @@\n"
        "+A=1\n"
        "+TOKEN=ghp_" + std::string(24, 'a') + "\n";
    const auto result = scan_added_diff_for_leaks(diff);
    LAPILLI_CHECK_EQ(result["scannedAddedLines"].get<int>(), 2);
    LAPILLI_CHECK_EQ(result["totalFindings"].get<int>(), 2);
    LAPILLI_CHECK_EQ(result["findings"][0]["rule"].get<std::string>(), std::string("sensitive-file"));
    LAPILLI_CHECK_EQ(result["findings"][1]["line"].get<int>(), 2);
    LAPILLI_CHECK(!result["truncated"].get<bool>());
}

LAPILLI_TEST("an .env template is not a sensitive file") {
    const auto result = scan_added_diff_for_leaks("+++ b/.env.example\n@@ -0,0 +1 @@\n+A=1\n");
    LAPILLI_CHECK_EQ(result["totalFindings"].get<int>(), 0);
}

LAPILLI_TEST("leak exclusion path rules") {
    LAPILLI_CHECK(is_generated_report_path("report/x.json"));
    LAPILLI_CHECK(is_generated_report_path("a\\b\\index.HTML"));
    LAPILLI_CHECK(is_test_path("src/__tests__/a.js"));
    LAPILLI_CHECK(is_test_path("lib/a.spec.ts"));
    LAPILLI_CHECK(!is_test_path("src/contest/a.js"));
}
