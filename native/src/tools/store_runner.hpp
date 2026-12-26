// Domain: native-parity
// `revisor-native store`: drives the ported state stores line by line for
// native/tests/parity/store-parity.mjs, which runs the same steps against the Node stores and
// compares the results and the database they leave.
//
// Protocol: one JSON object per line on stdin, one per line on stdout.
//   harness → runner   { "op": "open" | "call" | "tx" | "close", ... }   (see store-parity.mjs)
//   runner → harness   { "ask": "now" | "id", "source": "<name>" }       the harness owns clocks and
//                      ids, so Node and C++ stores opened on one file share them; it answers with
//                      { "value": "<string>" }
//                      { "event": { ... } }                              a store's onEvent
//                      { "result": ... } or { "error": { "name", "message" } }   the end of a step
#pragma once

namespace revisor::tools {

/** Runs the protocol until stdin ends. */
int run_store_protocol();

} // namespace revisor::tools
