// Domain: service-bootstrap
// revisor-native: the C++ port of Revisor (spec/plan/native-migration.md).
//   revisor-native version          JSON with the versions of the parts it is built from
//   revisor-native eval             runs ported functions on a JSON batch from stdin (parity scripts)
//   revisor-native eval --list      the function names eval knows
//   revisor-native store            drives the state stores line by line (store-parity.mjs)
//   revisor-native serve-bridge     the HTTP server with services answered by http-parity.mjs
//   revisor-native services         calls the store-backed server services (services-parity.mjs)
//   revisor-native local-pr         drives the LocalPrService write paths (local-pr-parity.mjs)
//   revisor-native serve [--port N] the native server on the real state DB (stage 4)
//   revisor-native state-retention  the operator's retention tool (scripts/state-retention.mjs)
//   revisor-native workspace        calls the worker's process / Git workspace layer (workspace-parity.mjs)
//   revisor-native merge            calls the merge path of stage 5e (merge-parity.mjs)
//   revisor-native checks           calls the registered-check launchers (checks-parity.mjs)
//   revisor-native review-tools     calls the Anatomia / codex-security / reviewer helpers (review-tools-parity.mjs)
//   revisor-native run-worker       the review worker that drains the queue (started by the server)
//   revisor-native shadow ...       the shadow run of stage 5f (prepare | run | compare)
//   revisor-native review-stage     one review stage, run by the worker's stage pools
//   revisor-native plan-run ...     runs an Augur execution plan (worker/plan_executor.hpp); not used by the review flow yet
#include "tools/eval.hpp"
#include "tools/serve_bridge.hpp"
#include "tools/checks_runner.hpp"
#include "tools/review_tools_runner.hpp"
#include "tools/workspace_runner.hpp"
#include "tools/local_pr_runner.hpp"
#include "tools/merge_runner.hpp"
#include "tools/plan_runner.hpp"
#include "worker/stage_child.hpp"
#if REVISOR_NATIVE_HAS_SQLITE
#include "tools/retention_tool.hpp"
#include "tools/serve_runner.hpp"
#include "tools/services_runner.hpp"
#include "tools/store_runner.hpp"
#include "tools/quiz_runner.hpp"
#include "tools/shadow_command.hpp"
#include "tools/worker_command.hpp"
#include "tools/review_queue_runner.hpp"
#endif

#include "lapilli/json.hpp"

#include <boost/version.hpp>
#if REVISOR_NATIVE_HAS_SQLITE
#include <sqlite3.h>
#endif

#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#ifndef REVISOR_NATIVE_VERSION
#define REVISOR_NATIVE_VERSION "0.0.0"
#endif

namespace {

int usage() {
    std::cerr << "usage: revisor-native version | eval [--list] | store | services | local-pr | serve [--port N] | state-retention ... | serve-bridge | workspace | merge | checks | review-tools | run-worker | shadow | review-stage | plan-run ... | review-queue <private-dir>\n";
    return 2;
}

int version() {
    lapilli::Json out = lapilli::Json::object();
    out["name"] = "revisor-native";
    out["version"] = REVISOR_NATIVE_VERSION;
    out["boost"] = std::to_string(BOOST_VERSION / 100000) + "." + std::to_string(BOOST_VERSION / 100 % 1000) + "." +
                   std::to_string(BOOST_VERSION % 100);
#if REVISOR_NATIVE_HAS_SQLITE
    out["sqlite"] = sqlite3_libversion();
#endif
    std::cout << lapilli::json::stringify(out) << "\n";
    return 0;
}

int eval(bool list) {
    if (list) {
        for (const std::string& name : revisor::tools::eval_functions()) std::cout << name << "\n";
        return 0;
    }
    const std::string input((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
    try {
        // A local test tool fed by the parity scripts: nlohmann's own parser without Lapilli's
        // budget callback, which grows quadratically on a batch of 100k+ calls.
        const lapilli::Json calls = lapilli::Json::parse(input);
        std::cout << lapilli::json::stringify(revisor::tools::eval_batch(calls)) << "\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "revisor-native eval: " << error.what() << "\n";
        return 1;
    }
}

} // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    if (argc < 2) return usage();
    const std::string command = argv[1];
    if (command == "version") return version();
    if (command == "eval") return eval(argc > 2 && std::string(argv[2]) == "--list");
    if (command == "serve-bridge") return revisor::tools::run_serve_bridge();
    if (command == "workspace") return revisor::tools::run_workspace_protocol();
    if (command == "merge") return revisor::tools::run_merge_protocol();
    if (command == "checks") return revisor::tools::run_checks_protocol();
    if (command == "review-tools") return revisor::tools::run_review_tools_protocol();
    if (command == "plan-run") return revisor::tools::run_plan_command(std::vector<std::string>(argv + 2, argv + argc));
    if (command == "review-stage" && argc == 2) return revisor::worker::run_review_stage_entry(std::cin, std::cout);
#if REVISOR_NATIVE_HAS_SQLITE
    if (command == "review-queue" && argc == 3) return revisor::tools::run_review_queue(argv[2]);
    if (command == "store") return revisor::tools::run_store_protocol();
    if (command == "services") return revisor::tools::run_services_protocol();
    if (command == "local-pr") return revisor::tools::run_local_pr_protocol();
    if (command == "state-retention") return revisor::tools::run_retention_tool(std::vector<std::string>(argv + 2, argv + argc));
    if (command == "serve") return revisor::tools::run_serve(std::vector<std::string>(argv + 2, argv + argc));
    if (command == "quiz") return revisor::tools::run_quiz_protocol();
    if (command == "shadow") return revisor::tools::run_shadow_command(std::vector<std::string>(argv + 2, argv + argc));
    if (command == "run-worker") return revisor::tools::run_worker_command(std::vector<std::string>(argv + 2, argv + argc));
#endif
    return usage();
}
