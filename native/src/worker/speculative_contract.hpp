// Domain: runtime-execution
#pragma once

#include "worker/speculation.hpp"

#include <string>

namespace revisor::worker::speculative {

using Path = std::filesystem::path;

void require(bool ok, const std::string& reason);
Json read(const Path& file);
std::string digest(const Json& object);
void check_checkout(const Json& plan, const Path& worktree);
Json reservation(const Json& plan, const Json& ticket, const Json& limits, PlanRunOptions& options);
Json evidence(const Json& plan, const Json& summary, const PlanRunOptions& options);
bool all_passed(const Json& plan, const Json& record, const Json& entry);

} // namespace revisor::worker::speculative
