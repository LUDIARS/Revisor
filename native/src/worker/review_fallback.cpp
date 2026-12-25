// Domain: review-plan
#include "worker/review_fallback.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "worker/review_runner_support.hpp"
#include "worker/reviewer.hpp"
#include "worker/support.hpp"

#include <optional>

namespace revisor::worker {

using namespace detail;
Json run_review_with_capacity_fallback(const Json& options, const ReviewCall& execute, const Json* forced_model) {
    if (!execute) js::throw_type_error("A reviewer executor function is required.");
    if (js::equals(member(&options, "purpose"), "auxiliary")) {
        Json call_options = js::spread_copy(options);
        call_options["forcedModel"] = "";
        call_options["forcedEffort"] = "";
        Json result = execute(call_options);
        if (js::nullish(ptr(result))) js::get_strict(ptr(result), "reviewer", "result.reviewer");
        result = js::spread_copy(result);
        if (js::nullish(member(&result, "reviewer"))) {
            const Json* reviewer = member(&options, "reviewer");
            if (reviewer != nullptr) result["reviewer"] = *reviewer;
            else if (result.contains("reviewer")) result.erase("reviewer");
        }
        return result;
    }
    const std::optional<std::string> forced_reviewer = forced_reviewer_for(forced_model);
    const Json* given = member(&options, "reviewer");
    const Json reviewer = forced_reviewer ? Json(*forced_reviewer) : opt(given);
    auto with_reviewer = [](const Json& source, const Json& value) {
        Json result = js::spread_copy(source);
        if (value.is_discarded()) result.erase("reviewer");
        else result["reviewer"] = value;
        return result;
    };
    Json first_options = js::spread_copy(options);
    if (reviewer.is_discarded()) first_options.erase("reviewer");
    else first_options["reviewer"] = reviewer;
    const Json first = execute(first_options);
    if (js::nullish(ptr(first))) js::get_strict(ptr(first), "ok", "first.ok");
    if (js::truthy(member(&first, "ok")) || !reviewer_capacity_unavailable(first)) return with_reviewer(first, reviewer);
    if (forced_reviewer) return with_reviewer(first, reviewer);
    const Json alternate = alternate_reviewer(reviewer.is_string() ? reviewer.get<std::string>() : js::to_string(&reviewer));
    Json second_options = js::spread_copy(options);
    second_options["reviewer"] = alternate;
    return with_reviewer(execute(second_options), alternate);
}

} // namespace revisor::worker
