// Domain: native-parity
// `revisor-native eval`: runs the ported pure functions on JSON input, so the parity scripts can
// feed the same vectors to the Node module and to C++.
//
// Input (stdin): a JSON array of calls, each { "fn": "<module>.<export>", "args": [ ... ] }.
// Output (stdout): a JSON array of the same length, each { "ok": true, "value": ... } or
// { "ok": false, "error": { "name": "TypeError", "message": "..." } }.
// Function names are the Node export names, prefixed with the module file name
// (for example "leakage.scanAddedDiffForLeaks").
#pragma once

#include "lapilli/json.hpp"

#include <string>
#include <vector>

namespace revisor::tools {

/** Runs one call; throws js::ThrownError for what the Node function would throw. */
lapilli::Json eval_call(const std::string& fn, const lapilli::Json& args);
/** Runs a batch as described above. */
lapilli::Json eval_batch(const lapilli::Json& calls);
/** The function names eval knows. */
std::vector<std::string> eval_functions();

} // namespace revisor::tools
