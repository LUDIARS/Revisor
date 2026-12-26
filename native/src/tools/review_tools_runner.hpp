// Domain: native-parity
// `revisor-native review-tools`: calls the review worker's tool launchers and the reviewer's prompt
// and report helpers (worker/review_tools.hpp) line by line for
// native/tests/parity/review-tools-parity.mjs, which makes the same calls on src/anatomia.mjs,
// src/anatomia-review-gate.mjs, src/project-orphans.mjs, src/security-scan.mjs, src/reviewer.mjs,
// src/codex-runtime.mjs, src/claude-capacity.mjs, src/forced-review-model.mjs,
// src/reviewer-failure.mjs, src/reviewer-prompt.mjs, src/antipattern-review.mjs and
// src/review-report.mjs with fake claude / codex / codex-security / Anatomia executables.
//
//   { "call": "<name>", "args": [ ... ] }  ->  { "value": ... }  or  { "error": { "name", "message" } }
//
// An argument left off the end of `args` stands for undefined, as does a key left out of an object.
#pragma once

namespace revisor::tools {

int run_review_tools_protocol();

} // namespace revisor::tools
