// Domain: native-parity
#pragma once

namespace revisor::tools {

/**
 * `revisor-native serve-bridge`: the stage 4 HTTP server with its services answered over
 * stdin/stdout by native/tests/parity/http-parity.mjs (one JSON object per line).
 *
 *   in  (first line)  {"env": {..}, "cwd": "..", "sessionToken": ".."}
 *   out               {"port": N}
 *   out               {"ask": "has" | "service" | "page", ...}   one at a time
 *   in                {"reply": {"value": v} | {"undefined": true} | {"error": {...}}, "identity"?: ".."}
 *   in  (any time)    {"publish": event}   one text frame to every WebSocket
 *   in                {"stop": true}       closes the server and exits
 */
int run_serve_bridge();

} // namespace revisor::tools
