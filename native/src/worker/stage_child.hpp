// Domain: review-queue-scheduling
// The stage worker process: src/worker-entry.mjs and the fork side of src/worker-pool.mjs.
//
// Node keeps `size` forked children per stage pool and talks to them over IPC. Lapilli's process
// runner has no live pipe, so this port starts `revisor-native review-stage` once per stage task:
// the request goes on stdin, the answer comes back as the last stdout line, and the progress
// records go through a private file the parent reads while the child runs. A crash in one stage
// still ends only that task, as with Node's forked children.
#pragma once

#include "worker/review_scheduler.hpp"

#include <iosfwd>
#include <optional>
#include <string>

namespace revisor::worker {

struct ChildStageOptions {
    /** The revisor-native executable (empty: the running one). */
    std::string executable;
    /** The child's working directory (empty: this process's). */
    std::string cwd;
    /** How often the parent reads the progress file while the child runs. */
    std::chrono::milliseconds progress_poll{100};
};

/** The launcher that runs each stage task in its own `revisor-native review-stage` process. */
StageLauncher child_stage_launcher(ChildStageOptions options = {});

/** The path of the running executable. */
std::string current_executable_path();

/**
 * `revisor-native review-stage`: reads { request, progressPath } from `in`, runs the stage
 * (runReviewWork with the real operations), appends each progress record to progressPath as one
 * JSON line, and writes { type: "result", result } or { type: "error", error } to `out`.
 */
int run_review_stage_entry(std::istream& in, std::ostream& out);

} // namespace revisor::worker
