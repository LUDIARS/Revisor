// Domain: local-pr-lifecycle
// `revisor cloud-build request|ingest|status` (src/cloud-build/*.mjs): the exchange of build requests
// and results with an external executor through a directory. Nothing is transferred or started
// here (spec/feature/cloud-build-exchange.md).
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>

namespace revisor::cli {

/** runCloudBuildCommand: nullopt unless args[0] is "cloud-build"; otherwise the exit code (0, or 2 for a refused result). */
std::optional<int> run_cloud_build_command(const Args& args, const Env& env, const Io& io);

namespace cloud_build {

/** canonicalJson of src/cloud-build/canonical.mjs: keys sorted by UTF-16 code units, no whitespace. */
std::string canonical_json(const Json& value);
/** digestOf: SHA-256 (hex) of canonical_json. */
std::string digest_of(const Json& value);
/**
 * Date.parse for the ISO date-time format (YYYY[-MM[-DD]][THH:mm[:ss[.s…]]][Z|±HH:mm]); a date-time
 * without a zone is local time, as in JavaScript. nullopt (NaN) for anything else.
 */
std::optional<double> parse_iso_time(std::string_view text);

} // namespace cloud_build
} // namespace revisor::cli
