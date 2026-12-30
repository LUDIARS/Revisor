// Domain: review-plan
#include "worker/autofix_run.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "logic/leakage.hpp"
#include "worker/registered_tests.hpp"
#include "worker/review_fallback.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/support.hpp"
#include "worker/test_autofix.hpp"
#include "worker/workspace.hpp"

namespace revisor::worker {

using namespace detail;
Json verify_autofix_plan(const Json& options, const std::function<Json(const Json&)>& run_tests) {
    const Json ci = run_tests(options);
    if (!tests_passed(ci))
        plain_error("Test autofix changed the review plan and the newly selected registered tests do not pass.");
    return ci;
}

std::string worktree_change_fingerprint(const std::string& cwd) {
    const std::string diff = git(cwd, {"diff", "--binary", "HEAD", "--"});
    const std::string untracked = git(cwd, {"ls-files", "--others", "--exclude-standard", "-z"});
    Json hashes = Json::array();
    std::size_t start = 0;
    for (std::size_t i = 0; i <= untracked.size(); ++i) {
        if (i == untracked.size() || untracked[i] == '\0') {
            const std::string path = untracked.substr(start, i - start);
            if (!path.empty()) hashes.push_back(Json::array({path, git(cwd, {"hash-object", "--", path})}));
            start = i + 1;
        }
    }
    Json value = Json::object();
    value["diff"] = diff;
    value["hashes"] = hashes;
    return lapilli::json::stringify(value);
}

std::string test_autofix_human_question(const Json* status) {
    if (js::equals(status, "model_failed"))
        return "自動テスト修正モデルが失敗しました。記録済みの登録テスト結果を確認してください";
    if (js::equals(status, "stalled"))
        return "自動テスト修正で進展がありません。失敗したテストまたは環境を確認してください";
    return "制限回数の自動テスト修正後も登録テストが失敗しています";
}

Json autofix_failing_tests(const AutofixInput& input) {
    Json active_reviewer = input.reviewer;
    const Json outcome = run_test_autofix_loop(
        input.initial_ci,
        [&](const Json& ci, int attempt, int max_attempts) {
            const std::string before = worktree_change_fingerprint(input.worktree_path);
            Json options = Json::object();
            options["reviewer"] = active_reviewer;
            options["cwd"] = input.worktree_path;
            const Json attempt_json = attempt;
            const Json max_json = max_attempts;
            options["prompt"] = build_test_autofix_prompt(&input.request, &ci, &attempt_json, &max_json);
            options["timeoutMs"] = input.reviewer_timeout_ms;
            options["purpose"] = "auxiliary";
            options["effort"] = "low";
            Json result = run_review_with_capacity_fallback(options, input.run_review, input.forced_review_model);
            const Json* reviewer = member(&result, "reviewer");
            active_reviewer = opt(reviewer);
            if (!js::truthy(member(&result, "ok"))) {
                result["changed"] = false;
                return result;
            }
            const Json profile = read_change_profile(input.worktree_path, input.merge_base);
            const Json leakage = logic::scan_added_diff_for_leaks(str_or_empty(member(&profile, "unifiedDiff")));
            if (findings_of(leakage) > 0)
                plain_error("Test autofix introduced potential information leakage; changes were discarded before "
                            "commit or push.");
            const std::string after = worktree_change_fingerprint(input.worktree_path);
            result["changed"] = before != after;
            return result;
        },
        [&] { return input.run_tests(input.test_options); });
    Json out = js::spread_copy(outcome);
    if (active_reviewer.is_discarded()) out.erase("reviewer");
    else out["reviewer"] = active_reviewer;
    return out;
}

} // namespace revisor::worker
