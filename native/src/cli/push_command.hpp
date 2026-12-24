// Domain: remote-publication
// `revisor push`: the branch push of src/branch-push.mjs (a work branch to GitHub, never the reviewed
// base) and `push --handoff` of src/push-handoff-command.mjs / src/push-handoff.mjs (one remote
// publication that Cc approved, recorded in the server's ledger and run under the publication lock).
#pragma once

#include "cli/context.hpp"

namespace revisor::cli {

/** The push command of src/cli.mjs (both forms). */
int run_push_command(const Args& args, const Env& env, const Io& io);

} // namespace revisor::cli
