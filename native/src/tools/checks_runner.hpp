// Domain: native-parity
// `revisor-native checks`: calls the review's external tool launchers (worker/registered_checks.hpp)
// line by line for native/tests/parity/checks-parity.mjs, which makes the same calls on src/ci.mjs,
// src/praesidium-ci.mjs, src/cpp-code-check-ci.mjs and the modules behind them over a copy of the same
// fixture, with fake executables and fake Augur / Anatomia folders.
//
//   { "call": "<name>", "args": [ ... ] }  ->  { "value": ..., "events": [...] }  or  { "error": { "name", "message" } }
//
// `events` lists the onCheckStarted / onCheckResult calls ({ "started": ... } / { "result": ... }) and the
// waits of the submodule retry ({ "wait": ms }) in the order they happened.
#pragma once

namespace revisor::tools {

int run_checks_protocol();

} // namespace revisor::tools
