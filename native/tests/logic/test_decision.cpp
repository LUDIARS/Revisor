// Domain: review-gate
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/complexity_comparison.hpp"
#include "logic/human_decision.hpp"
#include "logic/local_contracts.hpp"
#include "logic/merge_risk.hpp"
#include "logic/pr_disposition.hpp"
#include "logic/review_gate.hpp"
#include "logic/review_plan.hpp"
#include "logic/risk_reassessment.hpp"

#include "lapilli/test/check.hpp"

#include <cmath>
#include <string>

using namespace revisor;
using lapilli::Json;

LAPILLI_TEST("numbers print as JavaScript prints them") {
    LAPILLI_CHECK_EQ(js::number_to_string(12), std::string("12"));
    LAPILLI_CHECK_EQ(js::number_to_string(-2.5), std::string("-2.5"));
    LAPILLI_CHECK_EQ(js::number_to_string(0.1 + 0.2), std::string("0.30000000000000004"));
    LAPILLI_CHECK_EQ(js::number_to_string(1e21), std::string("1e+21"));
    LAPILLI_CHECK_EQ(js::number_to_string(123456789012345680000.0), std::string("123456789012345680000"));
    LAPILLI_CHECK_EQ(js::number_to_string(1e-7), std::string("1e-7"));
    LAPILLI_CHECK_EQ(js::number_to_string(0.000001), std::string("0.000001"));
    LAPILLI_CHECK_EQ(js::number_to_string(-0.0), std::string("0"));
    LAPILLI_CHECK_EQ(js::number_to_string(1.7976931348623157e308), std::string("1.7976931348623157e+308"));
}

LAPILLI_TEST("Math.round rounds halves up and keeps -0") {
    LAPILLI_CHECK_EQ(js::math_round(2.5), 3.0);
    LAPILLI_CHECK_EQ(js::math_round(-2.5), -2.0);
    LAPILLI_CHECK_EQ(js::math_round(0.49999999999999994), 0.0);
    LAPILLI_CHECK(std::signbit(js::math_round(-0.4)));
}

LAPILLI_TEST("ToNumber reads strings the way JavaScript does") {
    const Json text = " 0x1F ";
    LAPILLI_CHECK_EQ(js::to_number(&text), 31.0);
    const Json blank = "  ";
    LAPILLI_CHECK_EQ(js::to_number(&blank), 0.0);
    const Json bad = "12px";
    LAPILLI_CHECK(std::isnan(js::to_number(&bad)));
    LAPILLI_CHECK(std::isnan(js::to_number(nullptr)));
}

LAPILLI_TEST("a documentation change skips code analysis and the vulnerability pass") {
    const Json classification = Json{{"kinds", Json::array({"docs"})}, {"changedFiles", 1}, {"changedLines", 4}};
    const Json plan = logic::plan_review(classification, nullptr);
    LAPILLI_CHECK(!logic::stage_enabled(&plan, "anatomia_code_analysis"));
    LAPILLI_CHECK(!logic::stage_enabled(&plan, "security_review"));
    LAPILLI_CHECK(logic::stage_enabled(&plan, "leakage_scan"));
    LAPILLI_CHECK(!logic::code_analysis_gating(&plan));
    // An advisor can never switch the leakage scan off.
    const Json advice = Json{{"stages", Json::array({Json{{"id", "leakage_scan"}, {"run", false}}})}};
    const Json advised = logic::apply_advised_plan(plan, &advice);
    LAPILLI_CHECK(logic::stage_enabled(&advised, "leakage_scan"));
    LAPILLI_CHECK_EQ(advised["source"].get<std::string>(), std::string("advised"));
}

LAPILLI_TEST("the gate blocks on failed tests and leakage, and only advises on spec linkage") {
    const Json analysis = Json{
        {"domain", Json{{"hasTargetDomain", true}}},
        {"quality", Json{{"changedOrphans", Json::array()}}},
        {"architecture", Json{{"changedViolations", Json::array()},
                              {"verify", Json{{"pass", false}, {"gates", Json::array({Json{{"gate", "spec_linkage"}, {"pass", false}}})}}}}},
    };
    const Json input = Json{
        {"finalAnalysis", analysis},
        {"reviewerOutput", ""},
        {"leakage", Json{{"totalFindings", 2}}},
        {"ci", Json::array({Json{{"name", "unit"}, {"status", "failed"}, {"failed", 3}, {"domain", "core"}}})},
    };
    const Json outcome = logic::gate_outcome(input);
    LAPILLI_CHECK_EQ(outcome["reasons"][0].get<std::string>(), std::string("3 件の登録テストが失敗しました (core)"));
    LAPILLI_CHECK_EQ(outcome["reasons"][1].get<std::string>(), std::string("2 件の情報流出候補が残っています"));
    LAPILLI_CHECK_EQ(outcome["advisories"][0].get<std::string>(), std::string("Anatomia ゲートで所見があります: spec_linkage"));
}

LAPILLI_TEST("risk bands and the board's automatic merge agree") {
    LAPILLI_CHECK_EQ(logic::risk_band_of(20)["band"].get<std::string>(), std::string("low"));
    LAPILLI_CHECK_EQ(logic::risk_band_of(76)["band"].get<std::string>(), std::string("critical"));
    LAPILLI_CHECK(logic::risk_band_of(std::nan(""))["max"].is_null());
    const Json pr = Json{{"number", 4}, {"status", "open"}, {"checkStatus", "test_ok"}, {"reasons", Json::array()},
                         {"mergeRisk", Json{{"score", 12}, {"factors", Json::array()}}}};
    const Json settings = Json{{"autoMergeEnabled", true}, {"autoMergeRiskThreshold", 20}};
    const Json decided = logic::decide_pull_request(pr, &settings);
    LAPILLI_CHECK_EQ(decided["decision"]["state"].get<std::string>(), std::string("auto_ok"));
    LAPILLI_CHECK(decided["decision"]["autoMergeEligible"].get<bool>());
    const Json merge = logic::auto_merge_decision(pr, &settings);
    LAPILLI_CHECK(merge["merge"].get<bool>());
    LAPILLI_CHECK_EQ(merge["reason"].get<std::string>(), std::string("マージリスク 12 が閾値 20 以下です"));
    const Json strict = Json{{"autoMergeEnabled", true}, {"autoMergeRiskThreshold", 10}};
    LAPILLI_CHECK(!logic::auto_merge_decision(pr, &strict)["merge"].get<bool>());
}

LAPILLI_TEST("a person may lift a Genius card hold but not a failed test") {
    Json hold = Json{{"status", "open"}, {"checkStatus", "action_required"}, {"reviewer", "genius"}, {"headSha", "abc"},
                     {"reasons", Json::array({logic::kGeniusHumanDecisionReason})},
                     {"geniusGuidance", Json{{"cards", Json::array({Json{{"id", "c"}}})}}}};
    LAPILLI_CHECK(logic::is_human_overrideable_review_hold(&hold));
    const Json approved = logic::approved_pull_request_for_manual_merge(&hold);
    LAPILLI_CHECK_EQ(approved["checkStatus"].get<std::string>(), std::string("test_ok"));
    LAPILLI_CHECK_EQ(approved["reviewedHeadSha"].get<std::string>(), std::string("abc"));
    hold["ci"] = Json::array({Json{{"status", "failed"}}});
    hold["reviewer"] = "claude";
    LAPILLI_CHECK(logic::has_concrete_review_failure(&hold));
    LAPILLI_CHECK(!logic::is_human_overrideable_review_hold(&hold));
}

namespace {
Json complexity_side(const Json& functions) {
    return Json{{"complexity", Json{{"functions", functions.size()}, {"score", 80}}},
                {"functionComplexity",
                 Json{{"version", 1}, {"metric", "call-out-degree-plus-one"}, {"functions", functions}}}};
}
Json row(const char* key, const char* hash, int value) {
    return Json{{"key", key}, {"structuralHash", hash ? Json(hash) : Json(nullptr)}, {"value", value}};
}
} // namespace

LAPILLI_TEST("complexity compares matched functions and ignores a new one") {
    const Json before = complexity_side(Json::array({row("a", "h1", 1), row("b", "h2", 2)}));
    const Json after = complexity_side(Json::array({row("a", "h9", 5), row("moved", "h2", 2), row("c", "h3", 9)}));
    const Json out = logic::compare_complexity(&before, &after);
    LAPILLI_CHECK_EQ(out["mode"].get<std::string>(), std::string("matched-functions"));
    LAPILLI_CHECK_EQ(out["compared"].get<int>(), 2);
    LAPILLI_CHECK_EQ(out["added"].get<int>(), 1);
    LAPILLI_CHECK_EQ(out["addedMaximum"].get<int>(), 9);
    LAPILLI_CHECK_EQ(out["regressions"].size(), std::size_t{1});
    LAPILLI_CHECK_EQ(out["delta"].get<int>(), -50);
    const Json twin = complexity_side(Json::array({row("a", "h1", 1), row("a", "h2", 1)}));
    LAPILLI_CHECK_EQ(logic::compare_complexity(&twin, &after)["reason"].get<std::string>(),
                     std::string("Ambiguous existing function identities"));
}

LAPILLI_TEST("a high-risk PR is reviewed once more, then held") {
    Json pr = Json{{"status", "open"}, {"checkStatus", "test_ok"}, {"mergeRisk", Json{{"score", 140}}}};
    const Json on = true;
    LAPILLI_CHECK_EQ(logic::risk_reassessment_action(&pr, &on), std::string("retry"));
    pr["riskReassessment"] = Json{{"state", "reserved"}, {"originJobId", "j0"}};
    LAPILLI_CHECK_EQ(logic::risk_reassessment_action(&pr, &on), std::string("hold"));
    const Json job = Json{{"id", "j1"}, {"request", Json{{"riskReassessment", true}, {"headSha", "h"}}}};
    const Json done = logic::completed_risk_cycle(&pr, &job, nullptr);
    LAPILLI_CHECK_EQ(done["riskReassessment"]["state"].get<std::string>(), std::string("completed"));
    LAPILLI_CHECK_EQ(done["riskReassessment"]["reviewedHeadSha"].get<std::string>(), std::string("h"));
    pr["riskReassessment"] = done["riskReassessment"];
    pr["mergeRisk"]["score"] = 60;
    LAPILLI_CHECK_EQ(logic::risk_reassessment_action(&pr, &on), std::string("clear"));
}

LAPILLI_TEST("Date.parse accepts the ISO forms V8 accepts") {
    LAPILLI_CHECK(logic::iso_timestamp_parses("2026-12-14T10:00:00Z"));
    LAPILLI_CHECK(logic::iso_timestamp_parses("2026-12-14T10:00+0900"));
    LAPILLI_CHECK(logic::iso_timestamp_parses("2026-02-30T00:00Z"));
    LAPILLI_CHECK(logic::iso_timestamp_parses("2026-12-14T24:00:00.000"));
    LAPILLI_CHECK(!logic::iso_timestamp_parses("2026-12-14T24:00:00.001"));
    LAPILLI_CHECK(!logic::iso_timestamp_parses("2026-12-14T10:00:00 GMT"));
    LAPILLI_CHECK(!logic::iso_timestamp_parses("2026-13-01T00:00Z"));
    LAPILLI_CHECK(!logic::iso_timestamp_parses("2026-12-14T10:00+24:00"));
}

LAPILLI_TEST("a registered test must run inside the repository") {
    const auto registration = [](const char* cwd) {
        const Json body = Json{{"repository", "LUDIARS/Sample"},
                               {"root_path", "/srv/repos/sample"},
                               {"test_cases", Json::array({Json{{"name", "a"}, {"command", "node"}, {"cwd", cwd}}})}};
        return logic::validate_repository_registration(&body);
    };
    LAPILLI_CHECK_EQ(registration("./a/../b")["testCases"][0]["cwd"].get<std::string>(), std::string("./a/../b"));
    LAPILLI_CHECK_EQ(registration("x")["augurBlockTimeoutMs"].get<int>(), 1'800'000);
    for (const char* escaping : {"..", "a/../..", "..foo", "/abs"}) {
        bool thrown = false;
        try {
            registration(escaping);
        } catch (const js::ThrownError& error) {
            thrown = std::string(error.what()) == "test_cases[0].cwd must stay inside the repository.";
        }
        LAPILLI_CHECK(thrown);
    }
}
