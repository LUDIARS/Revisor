// Domain: review-plan
// Every tool of the review worker that is not a registered test. Each has its own file:
//   anatomia_review (Anatomia), security_scan (codex-security), codex_runtime and reviewer (the LLM
//   reviewer launch), review_prompt and review_report (what goes in and out).
// Process results are the objects src/process.mjs returns: {ok, stdout, stderr, exitCode[, timedOut]}.
// Errors are std::runtime_error ("Error"), js::ThrownError (TypeError) or RevisorError (ThrownError
// named "RevisorError"), with Node's messages.
#pragma once

#include "worker/anatomia_review.hpp"
#include "worker/codex_runtime.hpp"
#include "worker/review_prompt.hpp"
#include "worker/review_report.hpp"
#include "worker/reviewer.hpp"
#include "worker/security_scan.hpp"
