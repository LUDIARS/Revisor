// Domain: review-plan
#include "worker/review_runner_support.hpp"

#include "common/js_ops.hpp"
#include "logic/review_plan.hpp"
#include "worker/registered_tests.hpp"
#include "worker/security_scan.hpp"
#include "worker/support.hpp"
#include "worker/workspace.hpp"

namespace revisor::worker::detail {

bool is_true(const Json* value) { return value != nullptr && value->is_boolean() && value->get<bool>(); }

Json opt(const Json* value) { return value == nullptr ? Json(Json::value_t::discarded) : *value; }
const Json* ptr(const Json& value) { return value.is_discarded() ? nullptr : &value; }

Json value_or(const Json* value, const Json& fallback) { return js::nullish(value) ? fallback : *value; }

double findings_of(const Json& leakage) {
    const Json* total = member(&leakage, "totalFindings");
    return js::to_number(total);
}

bool change_kinds_differ(const Json* before, const Json* after) {
    const Json before_kinds = value_or(member(before, "kinds"), Json::array());
    const Json after_kinds = value_or(member(after, "kinds"), Json::array());
    Json storage_before;
    Json storage_after;
    const Json* before_length = js::length_of(&before_kinds, storage_before);
    const Json* after_length = js::length_of(&after_kinds, storage_after);
    if (!js::strict_equals(before_length, after_length)) return true;
    if (!before_kinds.is_array()) return false;
    for (const Json& kind : before_kinds)
        if (!after_kinds.is_array() || !js::includes(after_kinds, &kind)) return true;
    return false;
}

Json review_security_scan(const std::function<Json(const Json&)>& run_security, const Worktrees& worktrees,
                          const Json& leakage, const Json& ci, const Json& settings, const Json& plan) {
    if (!logic::stage_enabled(&plan, "security_review")) return skipped_security_scan("レビュー計画に不要なため");
    if (findings_of(leakage) > 0) return skipped_security_scan("情報流出検査でブロックされたため");
    if (!tests_passed(ci)) return skipped_security_scan("登録テストが失敗したため");
    Json options = Json::object();
    options["worktreePath"] = worktrees.head;
    options["diffBase"] = worktrees.merge_base;
    options["settings"] = settings;
    return run_security(options);
}

} // namespace revisor::worker::detail
