// Domain: review-gate
#include "worker/test_units.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "worker/support.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <string_view>

namespace revisor::worker {

using namespace detail;

namespace {

constexpr std::size_t kMaxKeyBytes = 96;
constexpr std::size_t kMaxShownNames = 5;
constexpr std::size_t kMaxShownUnits = 100;

/** What the protocol takes as a `key`: [A-Za-z0-9][A-Za-z0-9._-]{0,95} */
bool is_key(std::string_view text) {
    const auto alnum = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    return !text.empty() && text.size() <= kMaxKeyBytes && alnum(text.front())
           && std::ranges::all_of(text, [&](char c) { return alnum(c) || c == '.' || c == '_' || c == '-'; });
}

/** `{ total, passed, failed, skipped }` of a check: an Augur block brings its own, any other check counts as one. */
struct Counts {
    std::int64_t total = 0;
    std::int64_t passed = 0;
    std::int64_t failed = 0;
    std::int64_t skipped = 0;

    void add(const Json& outcome) {
        const Json* own_total = member(&outcome, "total");
        if (own_total != nullptr && own_total->is_number()) {
            const auto number = [&](const char* key) {
                const Json* value = member(&outcome, key);
                return value != nullptr && value->is_number() ? static_cast<std::int64_t>(value->get<double>()) : 0;
            };
            total += number("total");
            passed += number("passed");
            failed += number("failed");
            skipped += number("skipped");
            return;
        }
        const Json* status = member(&outcome, "status");
        ++total;
        if (js::equals(status, "passed")) ++passed;
        else if (js::equals(status, "skipped")) ++skipped;
        else ++failed;
    }
    Json json() const { return {{"total", total}, {"passed", passed}, {"failed", failed}, {"skipped", skipped}}; }
};

/** The worst status among the checks: error, failed, passed, skipped. */
std::string worst_status(const Json& outcomes) {
    constexpr std::string_view order[] = {"error", "failed", "passed", "skipped"};
    for (const std::string_view status : order)
        for (const Json& outcome : outcomes)
            if (js::equals(member(&outcome, "status"), status)) return std::string(status);
    return "failed";
}

Json counts_of(const Json& outcomes) {
    Counts counts;
    for (const Json& outcome : outcomes) counts.add(outcome);
    return counts.json();
}

// A controller may attach one timing snapshot per selected test. It never supplies a review verdict.
std::optional<std::int64_t> millis(const Json* value) {
    if (!value || !value->is_number()) return std::nullopt;
    const double ms = value->get<double>();
    if (!std::isfinite(ms) || ms < 0 || ms > 86'400'000) return std::nullopt;
    return static_cast<std::int64_t>(std::ceil(ms));
}

Json timing(const CheckOptions& options, std::size_t index, const std::string& name) {
    const Json* plan = member(&options.plan, "testTiming");
    const Json* tests = member(plan, "tests");
    if (!options.head_sha || options.head_sha->size() != 40 || !tests || !tests->is_array() || index >= tests->size()
        || !js::equals(member(plan, "prHeadSha"), *options.head_sha)) return nullptr;
    Json out = {{"prHeadSha", *options.head_sha}};
    for (const char* key : {"planDigest", "poolDigest", "run"}) {
        const Json* digest = member(plan, key);
        if (!digest || !digest->is_string()) return nullptr;
        const auto& text = digest->get_ref<const std::string&>();
        if (text.size() != 64 || text.find_first_not_of("0123456789abcdef") != std::string::npos) return nullptr;
        out[key] = text;
    }
    const Json& test = (*tests)[index];
    const auto predicted = millis(member(&test, "predictedMs"));
    if (!predicted || !js::equals(member(&test, "name"), name)) return nullptr;
    out["predictedMs"] = *predicted;
    out["speculativeParallelRequested"] = *predicted > 300'000;
    for (const char* key : {"queueMs", "remainingMs", "p50Ms", "p95Ms"}) {
        if (const auto ms = millis(member(&test, key))) out[key] = *ms;
    }
    for (const char* state : {"waiting", "running", "awaiting_seal", "failed", "cancelled", "timed_out", "superseded", "quarantined"}) {
        if (js::equals(member(&test, "state"), state)) out["state"] = state;
    }
    return out;
}

} // namespace

std::vector<BundleUnit> bundle_units(const std::vector<std::string>& names) {
    std::vector<BundleUnit> units;
    const std::size_t groups = std::min(names.size(), kMaxBundleUnits);
    std::set<std::string> taken;
    std::size_t first = 0;
    for (std::size_t group = 0; group < groups; ++group) {
        // The first (names.size() % groups) units take one test more than the others.
        const std::size_t count = names.size() / groups + (group < names.size() % groups ? 1 : 0);
        std::string key = names[first];
        if (count > 1) key = "tests-" + std::to_string(first + 1) + "-" + std::to_string(first + count);
        else if (!is_key(key)) key = "test-" + std::to_string(first + 1);
        for (int again = 1; !taken.insert(key).second; ++again)
            key = "test-" + std::to_string(first + 1) + (again > 1 ? "-" + std::to_string(again) : "");
        units.push_back({key, first, count});
        first += count;
    }
    return units;
}

TestUnits::TestUnits(const CheckOptions& options) : options_(options) { tell("begun", "setup", nullptr); }

void TestUnits::tell(const char* type, const std::string& step, const Json* result) const {
    if (!options_.on_unit) return;
    Json event = {{"type", type}, {"step", step}};
    if (result != nullptr) event["result"] = *result;
    options_.on_unit(event);
}

void TestUnits::end_setup(Json bundles) {
    if (setup_over_) return;
    setup_over_ = true;
    Json result = counts_of(setup_);
    if (!bundles.empty()) result["bundles"] = std::move(bundles);
    tell("ended", "setup", &result);
}

void TestUnits::setup_result(const Json& outcome) {
    const std::lock_guard lock(mutex_);
    setup_.push_back(outcome);
}

void TestUnits::plan(const std::vector<std::string>& names) {
    const std::lock_guard lock(mutex_);
    Json shown = Json::array();
    for (BundleUnit& unit : bundle_units(names)) {
        Json row = {{"key", unit.key}, {"count", unit.count}, {"names", Json::array()}};
        for (std::size_t i = unit.first; i < unit.first + std::min(unit.count, kMaxShownNames); ++i)
            row["names"].push_back(js::slice_units(names[i], kMaxShownUnits));
        // A grouped bundle does not have one test duration. Never compare its sum with the threshold.
        if (unit.count == 1) {
            Json snapshot = timing(options_, unit.first, names[unit.first]);
            if (!snapshot.is_null()) row["timing"] = std::move(snapshot);
        }
        shown.push_back(std::move(row));
        const std::size_t count = unit.count;
        bundles_.push_back({std::move(unit), false, count, Json::array()});
    }
    end_setup(std::move(shown));
}

void TestUnits::stop() {
    const std::lock_guard lock(mutex_);
    end_setup(Json::array());
}

TestUnits::Bundle* TestUnits::bundle_of(std::size_t test) {
    const auto found = std::ranges::find_if(
        bundles_, [&](const Bundle& bundle) { return test >= bundle.unit.first && test < bundle.unit.first + bundle.unit.count; });
    return found == bundles_.end() ? nullptr : &*found;
}

void TestUnits::begin(std::size_t test) {
    const std::lock_guard lock(mutex_);
    Bundle* bundle = bundle_of(test);
    if (bundle == nullptr || bundle->begun) return;
    bundle->begun = true;
    tell("begun", "bundle:" + bundle->unit.key, nullptr);
}

void TestUnits::end(std::size_t test, const Json& outcome) {
    const std::lock_guard lock(mutex_);
    Bundle* bundle = bundle_of(test);
    if (bundle == nullptr || bundle->left == 0) return;
    bundle->outcomes.push_back(outcome);
    if (--bundle->left != 0) return;
    Json result = counts_of(bundle->outcomes);
    result["status"] = worst_status(bundle->outcomes);
    if (bundle->unit.count == 1) {
        if (const auto actual = millis(member(&outcome, "durationMs")); actual && result["status"] != "skipped") {
            result["durationMs"] = *actual;
            const Json* name = member(&outcome, "name");
            if (name && name->is_string()) {
                const Json snapshot = timing(options_, test, name->get<std::string>());
                if (!snapshot.is_null()) result["predictionErrorMs"] = *actual - snapshot.at("predictedMs").get<std::int64_t>();
            }
        }
    }
    tell("ended", "bundle:" + bundle->unit.key, &result);
}

} // namespace revisor::worker
