// Domain: remote-publication
// `revisor guard-push` (the managed pre-push hook): src/push-guard.mjs guardMainPush,
// src/push-destination.mjs, src/outgoing-history.mjs and the repository lookup of
// src/revisor-api-repositories.mjs / src/repository-path.mjs. Installing the hook stays with the
// server (stage 5).
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace revisor::cli {

/** normalizeRemoteUrl: "host/path" in lower case without credentials, trailing "/" or ".git"; nullopt when unparsable. */
std::optional<std::string> normalize_remote_url(std::string_view value);
/** guardPushDestinations(args): git's pre-push positionals (remote name, URL). */
std::vector<std::string> guard_push_destinations(const Args& args);
/** resolveDestinationRemotes: the remotes that are exactly the destination ([] on any failure). */
std::vector<std::string> resolve_destination_remotes(const std::string& repo_path, const std::vector<std::string>& destinations);

/** outgoingRangeArgs. */
Args outgoing_range_args(const std::string& local_sha, const std::string& remote_sha, const std::vector<std::string>& remotes);

/** guardMainPush: { allowed, amendRequired, publicationRequired?, repository, blockedRefs?, findings, scannedAddedLines }. */
Json guard_main_push(const std::string& repo_path, const std::string& input, const Env& env,
                     const std::vector<std::string>& destinations);

/** The guard-push command of src/cli.mjs; writes its verdict to `io.err`. */
int run_guard_push(const Args& args, const Env& env, const Io& io);

/** `url.host` and `url.pathname` of new URL(scheme + opaque) for a non-special scheme (nullopt: unparsable). */
std::optional<std::pair<std::string, std::string>> non_special_location(std::string_view opaque);

/** new Date().toISOString(). */
std::string now_iso();

} // namespace revisor::cli
