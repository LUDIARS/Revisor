// Domain: native-parity
// `revisor-native workspace`: calls the review worker's process and workspace layer (worker/process.hpp,
// worker/workspace.hpp) line by line for native/tests/parity/workspace-parity.mjs, which makes the same
// calls on src/process.mjs, src/workspace.mjs, src/review-diff.mjs, src/scratch-space.mjs and
// src/git-trust.mjs over a copy of the same repositories.
//
//   { "call": "<name>", "args": [ ... ] }  ->  { "value": ... }  or  { "error": { "name", "message", "exitCode"? } }
#pragma once

namespace revisor::tools {

int run_workspace_protocol();

} // namespace revisor::tools
