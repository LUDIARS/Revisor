// Domain: review-chain
#include "chain/review_tree.hpp"

#include "common/js_ops.hpp"

#include <algorithm>
#include <array>
#include <ranges>
#include <utility>

namespace revisor::chain {

using portus::ChainProblem;
using portus::ChainTree;
using portus::UnitEffect;
using portus::UnitStatus;

namespace {

/** One kind of unit. A step is named by its path; `:` separates the key of a parallel unit ("checks/tests/bundle:unit"). */
struct StepRule {
    std::string_view path;
    /** The sibling it waits for, when the review has one. */
    std::string_view after;
    bool required;
    /** `error.kind` when the review breaks off in it. */
    std::string_view failure;
};

constexpr std::array<StepRule, 15> kSteps{{
    {"queue", "", true, "interrupted"},
    {"workspace", "queue", true, "git-unavailable"},
    {"narrative", "workspace", false, "generation-unavailable"},
    {"checks", "workspace", true, "review-aborted"},
    {"checks/leakage", "", true, "scan-failed"},
    {"checks/analysis", "leakage", true, "analysis-unavailable"},
    {"checks/analysis/head", "", true, "analysis-unavailable"},
    {"checks/analysis/baseline", "", true, "analysis-unavailable"},
    {"checks/tests", "leakage", true, "test-aborted"},
    {"checks/tests/setup", "", true, "test-aborted"},
    {"checks/tests/bundle", "setup", true, "test-aborted"},
    {"checks/security", "analysis", true, "scan-failed"},
    {"checks/reviewer", "tests", true, "generation-unavailable"},
    {"verdict", "checks", true, "store-failed"},
    {"auto-merge", "verdict", false, "merge-failed"},
}};

std::string_view path_of(std::string_view step) { return step.substr(0, step.find(':')); }

std::string_view key_of(std::string_view step) {
    const auto colon = step.find(':');
    return colon == std::string_view::npos ? std::string_view{} : step.substr(colon + 1);
}

std::string_view parent_of(std::string_view step) {
    const auto slash = path_of(step).rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : step.substr(0, slash);
}

std::string_view name_of(std::string_view step) {
    const std::string_view path = path_of(step);
    const auto slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

const StepRule* rule_of(std::string_view step) {
    const auto found = std::ranges::find(kSteps, path_of(step), &StepRule::path);
    return found == kSteps.end() ? nullptr : &*found;
}

ChainProblem superseded() { return {"superseded", false, std::nullopt}; }

std::string text(const Json& body, std::string_view key) {
    const Json* value = js::get(&body, key);
    return js::is_string(value) ? value->get<std::string>() : std::string();
}

Json only(const Json& body, std::initializer_list<std::string_view> keys) {
    Json out = Json::object();
    for (const std::string_view key : keys)
        if (const Json* value = js::get(&body, key); !js::nullish(value)) out[std::string(key)] = *value;
    return out;
}

} // namespace

portus::Json to_portus(const Json& value) {
    if (value.is_boolean()) return portus::Json(value.get<bool>());
    if (value.is_number()) return portus::Json(value.get<double>());
    if (value.is_string()) return portus::Json(value.get<std::string>());
    if (value.is_array()) {
        portus::Json out = portus::Json::array();
        for (const Json& item : value) out.push_back(to_portus(item));
        return out;
    }
    if (value.is_object()) {
        portus::Json out = portus::Json::object();
        for (const auto& [key, item] : value.items()) out.set(key, to_portus(item));
        return out;
    }
    return portus::Json(nullptr);
}

const std::string* ReviewTree::unit_of(std::string_view step) const {
    const auto found = std::ranges::find(units_, step, &Unit::step);
    return found == units_.end() ? nullptr : &found->unit;
}

UnitStatus ReviewTree::status_of(const ChainTree& tree, std::string_view step) const {
    const std::string* unit = unit_of(step);
    const portus::ChainUnit* row = unit != nullptr ? tree.find(*unit) : nullptr;
    return row != nullptr ? row->status : UnitStatus::skipped;
}

void ReviewTree::place(ChainTree& tree, std::string_view step, bool start, std::int64_t now_ms) {
    const StepRule* rule = rule_of(step);
    if (rule == nullptr) return;
    const std::string_view parent = parent_of(step);
    const std::string* parent_unit = parent.empty() ? nullptr : unit_of(parent);
    if (!parent.empty() && parent_unit == nullptr) return;
    portus::UnitSpec spec;
    spec.name = std::string(name_of(step));
    spec.key = std::string(key_of(step));
    spec.required = rule->required;
    spec.start = start;
    // A review of one part runs its stages in another order: a unit that begins now waits for nothing that is not over.
    const std::string waits_for = parent.empty() ? std::string(rule->after) : std::string(parent) + "/" + std::string(rule->after);
    // Without checks (the head conflicts with its base) the verdict follows the workspace.
    for (const std::string& sibling : {waits_for, std::string(step == "verdict" ? "workspace" : "")}) {
        const std::string* unit = rule->after.empty() || sibling.empty() ? nullptr : unit_of(sibling);
        if (unit == nullptr || (start && status_of(tree, sibling) != UnitStatus::succeeded)) continue;
        spec.after = *unit;
        break;
    }
    const ChainTree::Added added = tree.add(parent_unit != nullptr ? *parent_unit : root(tree), spec, now_ms);
    if (added.change == portus::ChainChange::ok) units_.push_back({std::string(step), added.unit});
}

void ReviewTree::begin(ChainTree& tree, std::string_view step, std::int64_t now_ms) {
    if (const std::string* unit = unit_of(step)) {
        if (status_of(tree, step) == UnitStatus::accepted) (void)tree.start(*unit, now_ms);
        return;
    }
    if (const std::string_view parent = parent_of(step); !parent.empty()) {
        begin(tree, parent, now_ms);
        if (status_of(tree, parent) != UnitStatus::running) return;
    }
    place(tree, step, true, now_ms);
    // Shown while it waits, so that a review that breaks off shows a skipped verdict.
    if (step == "checks" && unit_of("verdict") == nullptr) place(tree, "verdict", false, now_ms);
}

void ReviewTree::end(ChainTree& tree, std::string_view step, const Json& result, UnitEffect effect, std::int64_t now_ms) {
    const std::string* unit = unit_of(step);
    if (unit == nullptr || status_of(tree, step) != UnitStatus::running) return;
    if (result.is_object()) (void)tree.set_result(*unit, to_portus(result));
    (void)tree.finish(*unit, now_ms, effect);
}

void ReviewTree::end_running(ChainTree& tree, std::int64_t now_ms) {
    for (const Unit& unit : units_ | std::views::reverse)
        if (status_of(tree, unit.step) == UnitStatus::running) (void)tree.finish(unit.unit, now_ms, UnitEffect::none);
}

void ReviewTree::settle(ChainTree& tree, const Json& body, std::int64_t now_ms) {
    end_running(tree, now_ms);
    begin(tree, "verdict", now_ms);
    end(tree, "verdict", only(body, {"checkStatus", "reasons"}), UnitEffect::committed, now_ms);
}

void ReviewTree::fail(ChainTree& tree, std::int64_t now_ms) {
    bool blamed = false;
    for (const Unit& unit : units_ | std::views::reverse) {
        if (status_of(tree, unit.step) != UnitStatus::running) continue;
        const std::string prefix = unit.step + "/";
        const bool child_failed = std::ranges::any_of(units_, [&](const Unit& other) {
            return other.step.starts_with(prefix) && status_of(tree, other.step) == UnitStatus::failed;
        });
        if (child_failed) {
            (void)tree.finish(unit.unit, now_ms, UnitEffect::none);
        } else {
            const StepRule* rule = rule_of(unit.step);
            (void)tree.fail(unit.unit, {std::string(rule->failure), true, std::nullopt}, UnitEffect::none, now_ms);
        }
        blamed = true;
    }
    if (blamed) (void)tree.finish(root(tree), now_ms, UnitEffect::none);
    else (void)tree.fail(root(tree), {"review-aborted", true, std::nullopt}, UnitEffect::none, now_ms);
}

void ReviewTree::supersede(ChainTree& tree, std::int64_t now_ms) {
    for (const Unit& unit : units_ | std::views::reverse) (void)tree.fail(unit.unit, superseded(), UnitEffect::none, now_ms);
    (void)tree.fail(root(tree), superseded(), UnitEffect::none, now_ms);
}

void ReviewTree::apply(ChainTree& tree, const ReviewFact& fact) {
    const portus::ChainUnit* top = tree.find(root(tree));
    if (top == nullptr || portus::is_terminal(top->status)) return;
    const std::int64_t now_ms = fact.at_ms;
    if (const Json* data = js::get(&fact.body, "data"); data != nullptr && data->is_object()) (void)tree.set_data(to_portus(*data), now_ms);
    (void)tree.start(root(tree), now_ms);
    const std::string type = text(fact.body, "type");
    const std::string step = text(fact.body, "step");
    if (type == fact_type::queued) {
        if (unit_of("queue") != nullptr) return;
        place(tree, "queue", true, now_ms);
        place(tree, "workspace", false, now_ms);
        if (const std::string* unit = unit_of("queue")) (void)tree.set_result(*unit, to_portus(only(fact.body, {"lane", "ahead"})));
    } else if (type == fact_type::begun) {
        begin(tree, step, now_ms);
    } else if (type == fact_type::ended) {
        const Json* result = js::get(&fact.body, "result");
        const bool merged = step == "auto-merge" && js::truthy(js::get(result, "merged"));
        end(tree, step, result != nullptr ? *result : Json(), merged ? UnitEffect::committed : UnitEffect::none, now_ms);
    } else if (type == fact_type::verdict) {
        settle(tree, fact.body, now_ms);
    } else if (type == fact_type::closed) {
        end_running(tree, now_ms);
        (void)tree.finish(root(tree), now_ms, UnitEffect::committed);
    } else if (type == fact_type::failed) {
        fail(tree, now_ms);
    } else if (type == fact_type::superseded) {
        supersede(tree, now_ms);
    }
}

} // namespace revisor::chain
