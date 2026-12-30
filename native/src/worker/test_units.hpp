// Domain: review-gate
// The registered tests of a review as units of its chain (spec/interface/local-pr.md, 「審査の単位」): what is done
// before them (`setup`), and the bundles, which are told one by one while they run.
#pragma once

#include "lapilli/json.hpp"
#include "worker/check_options.hpp"

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace revisor::worker {

using lapilli::Json;

/** How many bundle units one review has at most. More tests than that share units, neighbours together. */
inline constexpr std::size_t kMaxBundleUnits = 40;

/** A bundle unit: the tests [first, first + count) of the plan. */
struct BundleUnit {
    /** The unit's `key`: the test's own name where it is one a key may be, else its place in the plan. */
    std::string key;
    std::size_t first = 0;
    std::size_t count = 1;
};

std::vector<BundleUnit> bundle_units(const std::vector<std::string>& names);

/**
 * Tells CheckOptions::on_unit { type: "begun" | "ended", step: "setup" | "bundle:<key>", result? }.
 * Thread-safe: bundles may run side by side. `options` must outlive it.
 */
class TestUnits {
public:
    /** Begins `setup`. */
    explicit TestUnits(const CheckOptions& options);

    /** One check of the setup has its result. */
    void setup_result(const Json& outcome);
    /** The setup is over and these tests follow; `begin` and `end` name them by their place. */
    void plan(const std::vector<std::string>& names);
    /** The setup is over and nothing follows. */
    void stop();
    void begin(std::size_t test);
    void end(std::size_t test, const Json& outcome);

private:
    struct Bundle {
        BundleUnit unit;
        bool begun = false;
        std::size_t left = 0;
        Json outcomes = Json::array();
    };

    void tell(const char* type, const std::string& step, const Json* result) const;
    Bundle* bundle_of(std::size_t test);
    void end_setup(Json bundles);

    const CheckOptions& options_;
    std::mutex mutex_;
    Json setup_ = Json::array();
    bool setup_over_ = false;
    std::vector<Bundle> bundles_;
};

} // namespace revisor::worker
