// Domain: native-parity
// `revisor-native merge`: calls the merge path of stage 5e (worker/merge_repository.hpp and the modules
// that follow it) line by line for native/tests/parity/merge-parity.mjs, which makes the same calls on
// src/merge-repository.mjs and its neighbours over a copy of the same repositories.
//
//   { "call": "<name>", "args": [ ... ] }  ->  { "value": ... }  or  { "error": { "name", "message", "exitCode"? } }
#pragma once

namespace revisor::tools {

int run_merge_protocol();

} // namespace revisor::tools
