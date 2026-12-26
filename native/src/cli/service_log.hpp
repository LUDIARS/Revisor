// Domain: runtime-diagnostics
// src/service-log.mjs for the CLI: one JSON line per event on stderr and, when REVISOR_LOG_DIR or
// VESTIGIUM_LOGS_DIR is set, appended to <dir>/revisor/<UTC date>.jsonl. Strings lose secret-looking
// lines, Authorization-style headers and URL credentials and are cut at 4,000 UTF-16 units; fields
// named like secrets are "[redacted]". A failure to log never stops the command.
#pragma once

#include "cli/context.hpp"

#include <ostream>
#include <string_view>

namespace revisor::cli {

/** buildRecord(event, detail, { level, timestamp, pid }). */
Json build_log_record(std::string_view event, const Json& detail, std::string_view level, const std::string& timestamp,
                      long long pid);

/** serviceLog(event, detail, { level }). */
void service_log(const Env& env, std::ostream& err, std::string_view event, const Json& detail,
                 std::string_view level = "info");

} // namespace revisor::cli
