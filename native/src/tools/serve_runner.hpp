// Domain: service-bootstrap
// `revisor-native serve [--port N]`: the native Revisor server on the real state DB
// (src/server.mjs startRevisor, as far as stage 4 goes). It serves the API, the CLI / hook API,
// the UI pages and /v1/pr-events on 127.0.0.1, fans the store's PR events out to the WebSockets,
// and runs the retention schedule (src/retention/retention-schedule.mjs). Calls that need git,
// a review run, releases or quizzes answer "not available in the native server yet" until
// stage 5. At start it wakes the review worker and names unreadable registered checkouts (stage 5d).
#pragma once

#include <string>
#include <vector>

namespace revisor::tools {

int run_serve(const std::vector<std::string>& args);

} // namespace revisor::tools
