// Domain: runtime-execution
#pragma once
#include "worker/plan_executor.hpp"

#include <string>

namespace revisor::tools {
int speculative_command(const std::string& path, const worker::PlanRunOptions& options, const std::string& pool,
                        const std::string& ticket, const std::string& seal);
} // namespace revisor::tools
