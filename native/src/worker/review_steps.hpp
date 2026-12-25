// Domain: review-plan
// Where one review is, as the units of its chain (spec/interface/local-pr.md, 「審査の単位」): the names of the steps
// the runner reports, and the counts each of them ends with. Internal to worker/.
#pragma once

#include "lapilli/json.hpp"

#include <cstddef>
#include <functional>

namespace revisor::worker {

using lapilli::Json;

/** LocalPrReporter::review_step's `step` names. */
namespace step {
inline constexpr const char* workspace = "workspace";
inline constexpr const char* narrative = "narrative";
inline constexpr const char* checks = "checks";
inline constexpr const char* leakage = "checks/leakage";
inline constexpr const char* analysis = "checks/analysis";
inline constexpr const char* analysis_head = "checks/analysis/head";
inline constexpr const char* analysis_baseline = "checks/analysis/baseline";
inline constexpr const char* tests = "checks/tests";
inline constexpr const char* security = "checks/security";
inline constexpr const char* reviewer = "checks/reviewer";
} // namespace step

/**
 * Says where one review is. A step that is not begun, or has ended, is not ended (again): the tree drops it.
 * Holds references: it must not outlive the review.
 */
class StepReport {
public:
    using Report = std::function<void(const Json& record)>;

    StepReport(const Report& report, const Json& request) : report_(report), request_(request) {}

    void begin(const char* name) const { send("begun", name, nullptr); }
    void end(const char* name, const Json& result) const { send("ended", name, &result); }

private:
    /** A failure is written to stderr, never thrown. */
    void send(const char* type, const char* name, const Json* result) const;

    const Report& report_;
    const Json& request_;
};

/** The length of an array, 0 for anything else. */
std::size_t size_of(const Json* value);
/** { functions?, violations } of an analysis. */
Json analysis_counts(const Json& analysis);
/** { total, passed, failed, skipped }: the registered checks by their status. */
Json test_counts(const Json& ci);
/** { findings } */
Json leakage_counts(const Json& leakage);
/** { findings?, status } */
Json security_outcome(const Json& security);

} // namespace revisor::worker
