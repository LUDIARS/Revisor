// Domain: review-gate
// src/review-gate.mjs: the merge gate over one review's evidence.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::logic {

bool has_analyzable_changed_anchors(const lapilli::Json* analysis);
/** needsTargetDomain(analysis, docsOrConfigOnly, codeDomainRequired, domainReviewEnabled); nullptr = undefined. */
bool needs_target_domain(const lapilli::Json* analysis, const lapilli::Json* docs_or_config_only,
                         const lapilli::Json* code_domain_required, const lapilli::Json* domain_review_enabled);
/** The same `a && b && …` chain as the value JS returns (a falsy flag comes back as given). */
lapilli::Json needs_target_domain_value(const lapilli::Json* analysis, const lapilli::Json* docs_or_config_only,
                                        const lapilli::Json* code_domain_required, const lapilli::Json* domain_review_enabled);
/** dualLayerFindings(analysis): [{message, blocking}]. */
lapilli::Json dual_layer_findings(const lapilli::Json* analysis);
/** gateOutcome(input): {reasons, advisories}. */
lapilli::Json gate_outcome(const lapilli::Json& input);

} // namespace revisor::logic
