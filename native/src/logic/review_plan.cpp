// Domain: review-plan
#include "logic/review_plan.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"

#include <initializer_list>
#include <map>
#include <string>

namespace revisor::logic {
namespace {

using lapilli::Json;

bool one_of(const Json* value, std::initializer_list<const char*> names) {
    for (const char* name : names)
        if (js::equals(value, name)) return true;
    return false;
}

bool is_inert_kind(const Json* kind) { return one_of(kind, {"docs", "asset", "generated"}); }
bool is_executable_kind(const Json* kind) { return one_of(kind, {"code", "infra", "config", "test"}); }

const Json& array_or_throw(const Json* value, const char* expression) {
    if (!js::is_array(value)) js::throw_type_error(std::string(expression) + " is not an array in revisor-native.");
    return *value;
}

const Json& kinds_of(const Json& classification) { return array_or_throw(js::get(&classification, "kinds"), "classification.kinds"); }

std::string kinds_label(const Json& classification) {
    const std::string joined = js::join(kinds_of(classification), "/");
    return joined.empty() ? "(なし)" : joined;
}

void put(Json& out, const char* key, const Json* value) {
    if (value) out[key] = *value;
    else out.erase(key);
}

Json decision(bool run, const std::string& reason) { return Json{{"run", run}, {"reason", reason}}; }

Json review_strategy() {
    return Json{{"tier", "model_review"},
                {"label", "モデルレビュー"},
                {"reason", "変更行数・Anatomiaドメイン数・変更種別から審査の構成と effort を選びます"}};
}

struct TestSelection {
    Json selected = Json::array();
    Json skipped = Json::array();
};

TestSelection select_test_cases(const Json& test_cases, const Json& classification) {
    TestSelection out;
    const Json& kinds = kinds_of(classification);
    const bool dependency_only = js::get(&classification, "dependencyOnly") && *js::get(&classification, "dependencyOnly") == true;
    static const Json executable = Json::array({"code", "infra", "config", "test"});
    for (const Json& test_case : test_cases) {
        const Json* always_value = js::get(&test_case, "always");
        const bool always = always_value && *always_value == true;
        const Json* declared = js::get(&test_case, "kinds");
        const Json* coverage = nullptr;
        if (!always) coverage = js::is_array(declared) && !declared->empty() ? declared : &executable;
        bool covers_dependency = false;
        if (dependency_only && coverage) {
            for (const Json& kind : *coverage)
                if (is_executable_kind(&kind)) covers_dependency = true;
        }
        bool covers = always || covers_dependency;
        if (!covers && coverage) {
            for (const Json& kind : *coverage)
                if (js::includes(kinds, &kind)) covers = true;
        }
        const Json* name = js::get(&test_case, "name");
        if (covers) {
            out.selected.push_back(name ? *name : Json(nullptr));
            continue;
        }
        Json skipped = Json::object();
        if (name) skipped["name"] = *name;
        skipped["reason"] = "変更種別 " + kinds_label(classification) + " を担当しないテストケースです";
        out.skipped.push_back(std::move(skipped));
    }
    return out;
}

Json stage_decision(const std::string& id, const Json& classification, const Json& review) {
    const bool executable = has_executable_change(classification);
    const Json* dependency = js::get(&classification, "dependencyOnly");
    const bool dependency_only = dependency && *dependency == true;
    const std::string kinds = js::join(kinds_of(classification), "/");
    if (id == "leakage_scan") return decision(true, "情報流出検査は変更種別に関係なく必須です");
    if (id == "anatomia_code_analysis") {
        if (dependency_only) return decision(false, "依存の更新だけの変更で、解析対象のソースが変わっていません");
        if (executable) return decision(true, "実行されるコードを含む変更です");
        return decision(false, "実行コードを含まない変更 (" + kinds + ") です");
    }
    if (id == "anatomia_domain_review")
        return decision(true, "ドキュメントも自身がドメインであり、ドメイン整合は常に確認します");
    if (id == "spec_requirements") return decision(true, "spec 要件の充足確認は常に行います");
    if (id == "security_review") {
        if (dependency_only) return decision(true, "依存の更新は脆弱性診断が最も要る変更です");
        if (executable) return decision(true, "実行されるコードを含む変更です");
        return decision(false, "実行コードを含まない変更 (" + kinds + ") には脆弱性診断は不要です");
    }
    return decision(true, review["reason"].get<std::string>());
}

struct ValidationSkips {
    bool review = false;
    bool genius = false;
    bool anatomia_domain = false;
};

ValidationSkips validation_skips(const Json* mode) {
    if (mode && mode->is_boolean() && mode->get<bool>()) return {true, true, true};
    if (!js::truthy(mode) || !(mode->is_object() || mode->is_array())) return {};
    const auto flag = [&](const char* key) {
        const Json* value = js::get(mode, key);
        return value && *value == true;
    };
    return {flag("costValidationSkipReview"), flag("costValidationSkipGenius"), flag("costValidationSkipAnatomiaDomain")};
}

Json stage_object(const Json& stage) { return stage.is_object() ? stage : Json::object(); }

Json advised_test_selection(const Json& plan, const Json& advice, bool coverage_required, Json& advised_skips) {
    const Json& selection = *js::get(&plan, "testSelection");
    const Json& selected_before = array_or_throw(js::get(&selection, "selected"), "plan.testSelection.selected");
    const Json& skipped_before = array_or_throw(js::get(&selection, "skipped"), "plan.testSelection.skipped");
    Json known = selected_before;
    for (const Json& entry : skipped_before) {
        const Json* name = js::get(&entry, "name");
        known.push_back(name ? *name : Json(nullptr));
    }
    const Json* asked = js::get(&advice, "testCases");
    if (!js::is_array(asked)) return selection;
    Json requested = Json::array();
    for (const Json& name : *asked)
        if (name.is_string() && js::includes(known, &name)) requested.push_back(name);
    Json added = Json::array();
    for (const Json& name : requested)
        if (!js::includes(selected_before, &name)) added.push_back(name);
    Json dropped = Json::array();
    for (const Json& name : selected_before)
        if (!js::includes(requested, &name)) dropped.push_back(name);
    Json selected = Json::array();
    const auto add_unique = [&](const Json& list) {
        for (const Json& name : list)
            if (!js::includes(selected, &name)) selected.push_back(name);
    };
    if (coverage_required) {
        add_unique(selected_before);
        add_unique(added);
    } else {
        add_unique(requested);
    }
    if (!coverage_required && !dropped.empty()) {
        advised_skips.push_back(
            Json{{"id", "registered_tests"}, {"reason", "管制プランナーが " + js::join(dropped, ", ") + " を省略しました"}});
    }
    Json skipped = Json::array();
    for (const Json& entry : skipped_before)
        if (!js::includes(selected, js::get(&entry, "name"))) skipped.push_back(entry);
    for (const Json& name : dropped)
        if (!js::includes(selected, &name)) skipped.push_back(Json{{"name", name}, {"reason", "管制プランナーが変更に不要と判断しました"}});
    return Json{{"selected", std::move(selected)}, {"skipped", std::move(skipped)}};
}

} // namespace

const Json& review_stages() {
    static const Json stages = Json::array({
        Json{{"id", "leakage_scan"}, {"label", "情報流出スキャン"}, {"mandatory", true}},
        Json{{"id", "registered_tests"}, {"label", "登録テスト"}, {"mandatory", false}},
        Json{{"id", "anatomia_code_analysis"}, {"label", "Anatomia コード解析"}, {"mandatory", false}},
        Json{{"id", "anatomia_domain_review"}, {"label", "Anatomia ドメインレビュー"}, {"mandatory", true}},
        Json{{"id", "spec_requirements"}, {"label", "spec 要件充足確認"}, {"mandatory", true}},
        Json{{"id", "security_review"}, {"label", "脆弱性診断"}, {"mandatory", false}},
        Json{{"id", "reviewer_autofix"}, {"label", "レビュー判断"}, {"mandatory", true}},
    });
    return stages;
}

const Json& stage_ids() {
    static const Json ids = [] {
        Json out = Json::array();
        for (const Json& stage : review_stages()) out.push_back(stage["id"]);
        return out;
    }();
    return ids;
}

bool is_mandatory_stage(const Json* id) {
    for (const Json& stage : review_stages())
        if (stage["mandatory"].get<bool>() && js::strict_equals(&stage["id"], id)) return true;
    return false;
}

bool has_executable_change(const Json& classification) {
    for (const Json& kind : kinds_of(classification))
        if (!is_inert_kind(&kind)) return true;
    return false;
}

Json plan_review(const Json& classification, const Json* test_cases) {
    static const Json no_tests = Json::array();
    const Json review = review_strategy();
    const TestSelection tests = select_test_cases(
        test_cases ? array_or_throw(test_cases, "testCases") : no_tests, classification);
    Json stages = Json::array();
    for (const Json& id_value : stage_ids()) {
        const std::string id = id_value.get<std::string>();
        Json stage = Json{{"id", id}};
        if (id == "registered_tests") {
            const bool run = !tests.selected.empty();
            stage["run"] = run;
            stage["reason"] = run ? js::number_to_string(static_cast<double>(tests.selected.size()))
                                        + " 件のテストケースが変更種別を担当します"
                                  : std::string("変更種別を担当する登録テストケースがありません");
        } else {
            const Json chosen = stage_decision(id, classification, review);
            stage["run"] = chosen["run"];
            stage["reason"] = chosen["reason"];
        }
        stages.push_back(std::move(stage));
    }
    Json profile = Json::object();
    const auto copy = [&](const char* key) {
        if (const Json* value = js::get(&classification, key)) profile[key] = *value;
    };
    copy("kinds");
    copy("counts");
    copy("changedFiles");
    copy("changedLines");
    copy("docsOnly");
    copy("docsOrConfigOnly");
    const Json* code_domain = js::get(&classification, "codeDomainRequired");
    profile["codeDomainRequired"] = !(code_domain && *code_domain == false);
    copy("dependencyOnly");
    copy("touchesSpec");
    const Json* native = js::get(&classification, "nativeSources");
    profile["nativeSources"] = native && *native == true;
    copy("runtimeSurfaces");
    Json plan = Json::object();
    plan["source"] = "deterministic";
    plan["advisor"] = nullptr;
    plan["advisorError"] = nullptr;
    plan["changeProfile"] = std::move(profile);
    plan["review"] = review;
    plan["stages"] = std::move(stages);
    plan["testSelection"] = Json{{"selected", tests.selected}, {"skipped", tests.skipped}};
    plan["advisedSkips"] = Json::array();
    return plan;
}

Json apply_cost_validation_mode(const Json& plan, const Json* mode) {
    const ValidationSkips skips = validation_skips(mode);
    if (!skips.review && !skips.genius && !skips.anatomia_domain) return plan;
    const std::string reason = "コスト・品質・速度の検証モードにより skipped";
    Json skipped_ids = Json::array();
    if (skips.review) skipped_ids.push_back("reviewer_autofix");
    if (skips.genius) skipped_ids.push_back("genius_judgment");
    if (skips.anatomia_domain) skipped_ids.push_back("anatomia_domain_review");
    Json out = plan.is_object() ? plan : Json::object();
    out["validationMode"] = Json{{"enabled", true}, {"skipped", skipped_ids}};
    if (skips.review)
        out["review"] = Json{{"tier", "model_review"}, {"label", "検証モード（モデルレビュー skipped）"}, {"reason", reason}};
    else
        put(out, "review", js::get(&plan, "review"));
    Json stages = Json::array();
    for (const Json& stage : array_or_throw(js::get(&plan, "stages"), "plan.stages")) {
        const Json* id = js::get(&stage, "id");
        const bool skip = (skips.review && js::equals(id, "reviewer_autofix"))
                          || (skips.anatomia_domain && js::equals(id, "anatomia_domain_review"));
        if (!skip) {
            stages.push_back(stage);
            continue;
        }
        Json changed = stage_object(stage);
        changed["run"] = false;
        changed["status"] = "skipped";
        changed["reason"] = reason;
        stages.push_back(std::move(changed));
    }
    if (skips.genius)
        stages.push_back(Json{{"id", "genius_judgment"}, {"run", false}, {"status", "skipped"}, {"reason", reason}});
    out["stages"] = std::move(stages);
    return out;
}

Json plan_verification(const Json& input) {
    static const Json no_tests = Json::array();
    const Json* classification = js::get(&input, "classification");
    if (!classification) js::throw_type_error("Cannot read properties of undefined (reading 'kinds')");
    const Json* enabled = js::get(&input, "validationModeEnabled");
    const Json* mode = js::get(&input, "validationMode");
    static const Json no_mode = false;
    const Json* chosen = enabled ? enabled : (mode ? mode : &no_mode);
    return apply_cost_validation_mode(plan_review(*classification, js::get(&input, "testCases")), chosen);
}

std::string review_tier(const Json* plan) {
    const Json* tier = js::get(js::get(plan, "review"), "tier");
    if (!js::equals(tier, "model_review")) throw js::ThrownError("Error", "Review plan has no valid review cost tier.");
    return tier->get<std::string>();
}

bool stage_enabled(const Json* plan, std::string_view id) {
    if (!js::truthy(plan)) return true;
    const Json* stages = js::get(plan, "stages");
    if (!js::is_array(stages)) return true;
    for (const Json& candidate : *stages) {
        if (js::equals(js::get(&candidate, "id"), id)) {
            const Json* run = js::get(&candidate, "run");
            return !(run && *run == false);
        }
    }
    return true;
}

bool code_analysis_gating(const Json* plan) {
    if (stage_enabled(plan, "anatomia_code_analysis")) return true;
    const Json* skips = js::get(plan, "advisedSkips");
    if (!js::is_array(skips)) return false;
    for (const Json& entry : *skips)
        if (js::equals(js::get(&entry, "id"), "anatomia_code_analysis")) return true;
    return false;
}

Json selected_test_cases(const Json* plan, const Json& test_cases) {
    if (!js::truthy(plan)) return test_cases;
    const Json* selected = js::get(js::get(plan, "testSelection"), "selected");
    static const Json none = Json::array();
    const Json& names = js::nullish(selected) ? none : *selected;
    Json out = Json::array();
    for (const Json& test_case : test_cases)
        if (js::includes(names, js::get(&test_case, "name"))) out.push_back(test_case);
    return out;
}

Json skipped_test_outcomes(const Json* plan) {
    const Json* skipped = js::get(js::get(plan, "testSelection"), "skipped");
    Json out = Json::array();
    if (!js::is_array(skipped)) return out;
    for (const Json& entry : *skipped) {
        Json outcome = Json::object();
        put(outcome, "name", js::get(&entry, "name"));
        outcome["status"] = "skipped";
        outcome["exitCode"] = nullptr;
        outcome["durationMs"] = 0;
        put(outcome, "reason", js::get(&entry, "reason"));
        out.push_back(std::move(outcome));
    }
    return out;
}

Json apply_advised_plan(const Json& plan, const Json* advice) {
    if (!js::truthy(advice) || !(advice->is_object() || advice->is_array())) return plan;
    const Json* profile = js::get(&plan, "changeProfile");
    bool executable = false;
    for (const Json& kind : array_or_throw(js::get(profile, "kinds"), "plan.changeProfile.kinds"))
        if (is_executable_kind(&kind)) executable = true;
    const Json* dependency = js::get(profile, "dependencyOnly");
    const bool coverage_required = executable || (dependency && *dependency == true);
    std::map<std::string, const Json*> requested;
    const Json* asked = js::get(advice, "stages");
    if (js::is_array(asked)) {
        for (const Json& stage : *asked)
            if (js::truthy(&stage) && js::is_string(js::get(&stage, "id")))
                requested[js::get(&stage, "id")->get<std::string>()] = &stage;
    }
    Json advised_skips = Json::array();
    Json stages = Json::array();
    for (const Json& stage : array_or_throw(js::get(&plan, "stages"), "plan.stages")) {
        const Json* id = js::get(&stage, "id");
        const Json* request = nullptr;
        if (js::is_string(id)) {
            auto it = requested.find(id->get<std::string>());
            if (it != requested.end()) request = it->second;
        }
        const Json* run_request = js::get(request, "run");
        if (!request || !run_request || !run_request->is_boolean()) {
            stages.push_back(stage);
            continue;
        }
        const Json* reason_value = js::get(request, "reason");
        std::string reason = "管制プランナーの判断";
        if (js::is_string(reason_value)) {
            const std::string trimmed = js::trim(reason_value->get<std::string>());
            if (!trimmed.empty()) reason = js::slice_units(trimmed, 300);
        }
        const bool stage_runs = js::truthy(js::get(&stage, "run"));
        if (run_request->get<bool>()) {
            if (stage_runs) stages.push_back(stage);
            else stages.push_back(Json{{"id", id ? *id : Json(nullptr)}, {"run", true}, {"reason", reason + " (管制プランナーが追加)"}});
            continue;
        }
        if (is_mandatory_stage(id)) {
            if (!stage_runs) {
                stages.push_back(stage);
                continue;
            }
            Json changed = stage_object(stage);
            changed["reason"] = js::to_string(js::get(&stage, "reason")) + " (管制プランナーの省略要求は必須ステージのため却下)";
            stages.push_back(std::move(changed));
            continue;
        }
        if (js::equals(id, "registered_tests") && coverage_required) {
            Json changed = stage_object(stage);
            changed["reason"] = js::to_string(js::get(&stage, "reason"))
                                + " (実行コードまたは依存更新を含むため管制プランナーの省略要求は却下)";
            stages.push_back(std::move(changed));
            continue;
        }
        if (!stage_runs) {
            stages.push_back(stage);
            continue;
        }
        advised_skips.push_back(Json{{"id", *id}, {"reason", reason}});
        stages.push_back(Json{{"id", *id}, {"run", false}, {"reason", reason + " (管制プランナー判断)"}});
    }
    bool tests_enabled = true;
    for (const Json& stage : stages) {
        if (js::equals(js::get(&stage, "id"), "registered_tests")) {
            const Json* run = js::get(&stage, "run");
            tests_enabled = !(run && *run == false);
            break;
        }
    }
    Json test_selection;
    if (tests_enabled) {
        test_selection = advised_test_selection(plan, *advice, coverage_required, advised_skips);
    } else {
        const Json* selection = js::get(&plan, "testSelection");
        Json skipped = array_or_throw(js::get(selection, "skipped"), "plan.testSelection.skipped");
        for (const Json& name : array_or_throw(js::get(selection, "selected"), "plan.testSelection.selected"))
            skipped.push_back(Json{{"name", name}, {"reason", "管制プランナーが登録テストを不要と判断しました"}});
        test_selection = Json{{"selected", Json::array()}, {"skipped", std::move(skipped)}};
    }
    Json out = plan;
    out["source"] = "advised";
    const Json* advisor = js::get(advice, "advisor");
    put(out, "advisor", js::is_string(advisor) ? advisor : js::get(&plan, "advisor"));
    out["stages"] = std::move(stages);
    out["testSelection"] = std::move(test_selection);
    out["advisedSkips"] = std::move(advised_skips);
    return out;
}

} // namespace revisor::logic
