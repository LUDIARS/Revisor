// Domain: review-gate
#include "logic/complexity_comparison.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"

#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace revisor::logic {
namespace {

using lapilli::Json;

constexpr const char* kMetric = "call-out-degree-plus-one";

double score(double value) { return js::math_round(100 / (1 + js::math_max(0, value - 1) / 4)); }

bool is_integer(const Json* value) {
    if (!js::is_number(value)) return false;
    const double n = value->get<double>();
    return std::isfinite(n) && std::floor(n) == n;
}

bool valid(const Json* snapshot, const Json* expected_count) {
    const Json* version = js::get(snapshot, "version");
    if (!(js::is_number(version) && version->get<double>() == 1)) return false;
    if (!js::equals(js::get(snapshot, "metric"), kMetric)) return false;
    const Json* functions = js::get(snapshot, "functions");
    if (!js::is_array(functions) || !js::is_number(expected_count)) return false;
    if (static_cast<double>(functions->size()) != expected_count->get<double>()) return false;
    for (const Json& row : *functions) {
        const Json* key = js::get_strict(&row, "key", "row.key");
        const Json* hash = js::get(&row, "structuralHash");
        const Json* value = js::get(&row, "value");
        if (!js::is_string(key) || key->get_ref<const std::string&>().empty()) return false;
        if (!(hash && (hash->is_null() || hash->is_string()))) return false;
        if (!is_integer(value) || value->get<double>() < 1) return false;
    }
    return true;
}

Json legacy(const Json* before, const Json* after, const char* reason) {
    const Json* base_functions = js::get(js::get(before, "complexity"), "functions");
    const Json* base_score = js::get(js::get(before, "complexity"), "score");
    const Json* head_score = js::get(js::get(after, "complexity"), "score");
    const bool comparable = js::is_number(base_functions) && base_functions->get<double>() > 0 && js::is_number(base_score)
                            && js::is_number(head_score);
    return Json{{"mode", "legacy-aggregate"},
                {"metric", kMetric},
                {"reason", reason},
                {"delta", comparable ? js::number(head_score->get<double>() - base_score->get<double>()) : Json(nullptr)}};
}

// The rows still unmatched, in their original order (a JS Set of row objects).
struct Remaining {
    const Json* rows;
    std::vector<bool> left;
    explicit Remaining(const Json& functions) : rows(&functions), left(functions.size(), true) {}
    std::size_t size() const {
        std::size_t n = 0;
        for (bool flag : left) n += flag ? 1 : 0;
        return n;
    }
};

// index(rows, field): groups by a truthy field value, keys in first-seen order (the values are strings).
std::vector<std::pair<std::string, std::vector<std::size_t>>> index_of(const Remaining& remaining, const char* field) {
    std::vector<std::pair<std::string, std::vector<std::size_t>>> groups;
    std::unordered_map<std::string, std::size_t> position;
    for (std::size_t i = 0; i < remaining.left.size(); ++i) {
        if (!remaining.left[i]) continue;
        const Json* key = js::get(&(*remaining.rows)[i], field);
        if (!js::truthy(key)) continue;
        const std::string name = key->get<std::string>();
        const auto [it, inserted] = position.try_emplace(name, groups.size());
        if (inserted) groups.emplace_back(name, std::vector<std::size_t>{i});
        else groups[it->second].second.push_back(i);
    }
    return groups;
}

} // namespace

Json compare_complexity(const Json* before, const Json* after) {
    const Json* base = js::get(before, "functionComplexity");
    const Json* head = js::get(after, "functionComplexity");
    if (!valid(base, js::get(js::get(before, "complexity"), "functions"))
        || !valid(head, js::get(js::get(after, "complexity"), "functions")))
        return legacy(before, after, "Function snapshots unavailable or invalid");
    const Json& base_rows = (*base)["functions"];
    const Json& head_rows = (*head)["functions"];
    Remaining remaining_base(base_rows);
    Remaining remaining_head(head_rows);
    std::vector<std::pair<std::size_t, std::size_t>> pairs;
    const auto match = [&](const char* field, bool reject_ambiguous) {
        const auto old_groups = index_of(remaining_base, field);
        const auto next_groups = index_of(remaining_head, field);
        std::unordered_map<std::string_view, const std::vector<std::size_t>*> next_by_key;
        for (const auto& [next_key, next_rows] : next_groups) next_by_key.emplace(next_key, &next_rows);
        for (const auto& [key, rows] : old_groups) {
            const auto found = next_by_key.find(key);
            if (found == next_by_key.end()) continue;
            const std::vector<std::size_t>* targets = found->second;
            if (rows.size() != 1 || targets->size() != 1) {
                if (reject_ambiguous) return false;
                continue;
            }
            pairs.emplace_back(rows[0], (*targets)[0]);
            remaining_base.left[rows[0]] = false;
            remaining_head.left[(*targets)[0]] = false;
        }
        return true;
    };
    if (!match("key", true)) return legacy(before, after, "Ambiguous existing function identities");
    match("structuralHash", false);
    const auto unchanged_body = [&](const std::pair<std::size_t, std::size_t>& pair) {
        const Json& old_hash = base_rows[pair.first]["structuralHash"];
        const Json& next_hash = head_rows[pair.second]["structuralHash"];
        return !old_hash.is_null() && js::strict_equals(&old_hash, &next_hash);
    };
    const auto value_of = [](const Json& row) { return row["value"].get<double>(); };
    std::size_t graph_context_changes = 0;
    Json regressions = Json::array();
    double delta = 0;
    for (const auto& pair : pairs) {
        const double old_value = value_of(base_rows[pair.first]);
        const double next_value = value_of(head_rows[pair.second]);
        if (unchanged_body(pair) && old_value != next_value) ++graph_context_changes;
        if (next_value > old_value && !unchanged_body(pair)) {
            const double score_delta = score(next_value) - score(old_value);
            regressions.push_back(Json{{"key", head_rows[pair.second]["key"]},
                                       {"before", js::number(old_value)},
                                       {"after", js::number(next_value)},
                                       {"scoreDelta", js::number(score_delta)}});
            delta = js::math_min(delta, score_delta);
        }
    }
    double added_maximum = 0;
    for (std::size_t i = 0; i < remaining_head.left.size(); ++i)
        if (remaining_head.left[i]) added_maximum = js::math_max(added_maximum, value_of(head_rows[i]));
    Json out = Json::object();
    out["mode"] = "matched-functions";
    out["metric"] = kMetric;
    out["compared"] = pairs.size();
    out["added"] = remaining_head.size();
    out["removed"] = remaining_base.size();
    out["addedMaximum"] = js::number(added_maximum);
    out["delta"] = pairs.empty() ? Json(nullptr) : js::number(delta);
    out["graphContextChanges"] = graph_context_changes;
    out["regressions"] = std::move(regressions);
    return out;
}

} // namespace revisor::logic
