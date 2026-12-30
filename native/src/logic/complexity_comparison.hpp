// Domain: review-gate
// src/complexity-comparison.mjs: compare matched functions instead of aggregate scores.
#pragma once

#include "lapilli/json.hpp"

namespace revisor::logic {

/** compareComplexity(before, after); nullptr is undefined. */
lapilli::Json compare_complexity(const lapilli::Json* before, const lapilli::Json* after);

} // namespace revisor::logic
