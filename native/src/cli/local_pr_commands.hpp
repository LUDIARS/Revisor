// Domain: local-pr-lifecycle
// The local PR commands of src/local-pr-commands.mjs (pr submit / list / show / retry / fast-lane /
// close / merge / bypassed / unsynced / bypass-reviewed, repo register / list / divergence /
// set-workflow, queue status, sweep, publish-pending). They validate with the same checks as the
// HTTP API and then call the server's loopback API; `repo divergence` also reads git here.
#pragma once

#include "cli/context.hpp"

#include <optional>

namespace revisor::cli {

/** nullopt when `args` is not one of these commands. */
std::optional<int> run_local_pr_command(const Args& args, const Env& env, const Io& io);

/** resolveRepositoryWorkflow(repository, env) of src/repository-workflow.mjs. */
std::string resolve_repository_workflow(const Json* repository, const Env& env);

/** The divergence of a registered checkout's base from origin (src/base-divergence.mjs). */
Json inspect_base_divergence(const Json* root_path, const Json* base_ref);

} // namespace revisor::cli
