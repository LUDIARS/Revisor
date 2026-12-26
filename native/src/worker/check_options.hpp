// Domain: review-gate
// The options every check of a review takes, and how a check reports its start and result.
#pragma once

#include "lapilli/json.hpp"
#include "lapilli/process.hpp"

#include <functional>
#include <optional>
#include <string>

namespace revisor::worker {

using lapilli::Json;

using EnvList = lapilli::process::EnvList;

/** The review's options for the check sequence (the Node `options` object). */
struct CheckOptions {
    std::string worktree_path;
    std::string merge_base; // empty: unknown
    Json anatomia_folder;   // the setting as given
    std::string augur_folder;
    long long augur_block_timeout_ms = 30LL * 60'000;
    Json test_cases = Json::array();
    Json plan;              // null: none
    Json target_domains = Json::array();
    std::optional<std::string> head_sha;
    std::optional<EnvList> env; // unset: this process's
    std::string platform;       // empty: this platform (linux, win32, darwin)
    /** Holds back each wait of the submodule retry (tests); default sleeps. */
    std::function<void(int)> wait;
    std::function<void(const Json&)> on_check_started;
    std::function<void(const Json&)> on_check_result;
    /** The tests as units of the review's chain (test_units.hpp). One call at a time, from any thread. */
    std::function<void(const Json&)> on_unit;
};

} // namespace revisor::worker

/** Internal to worker/. */
namespace revisor::worker::detail {

double elapsed_since(double started);
std::string platform_of(const CheckOptions& options);
EnvList env_of(const CheckOptions& options);
void started(const CheckOptions& options, const std::string& name);
void reported(const CheckOptions& options, const Json& outcome);
/** text.slice(0, limit) and text.length > limit, in UTF-16 units. */
Json limited_output(const std::string& text, std::size_t limit);

} // namespace revisor::worker::detail
