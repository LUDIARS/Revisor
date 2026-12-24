// Domain: native-parity
// `revisor-native services`: calls the store-backed server services (server/store_services.hpp)
// line by line for native/tests/parity/services-parity.mjs, which makes the same calls on the
// Node LocalPrService / job store / review-work view / handoff ledger over a copy of the same DB.
//
//   first line          { "env": { ... } }                    opens the stores (answers { "ready": true })
//   then                { "call": "<name>", "args": [ ... ] }
//   answer              { "value": ..., "identity": "..." }   undefined is { "$undefined": true }
//                       { "error": { "name", "message", "status"?, "body"? } }
#pragma once

namespace revisor::tools {

int run_services_protocol();

} // namespace revisor::tools
