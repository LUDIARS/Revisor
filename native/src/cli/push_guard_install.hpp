// Domain: remote-publication
// Installing the managed pre-push hook: pushGuardNeedsInstall and installPushGuard of
// src/push-guard.mjs. The hook runs `<runtime> <cli> guard-push --repo <repo> --state <state>`; the
// native CLI is its own runtime, so `node_path` is empty there and the hook starts the CLI directly.
#pragma once

#include <optional>
#include <string>

namespace revisor::cli {

struct PushGuardInstall {
    std::string repo_path;
    std::string cli_path;
    std::string state_path;
    /** The runtime that starts `cli_path` (Node: process.execPath); nullopt for a native CLI. */
    std::optional<std::string> node_path;
};

/** The hook's first line after the shebang. */
inline constexpr const char* kManagedHookMarker = "# LUDIARS Revisor managed pre-push hook";

/** pushGuardNeedsInstall: whether `<git-common-dir>/revisor-hooks/pre-push` is missing or stale. */
bool push_guard_needs_install(const PushGuardInstall& options);
/** installPushGuard: writes the hook, the proxies of the original hooks, sets core.hooksPath; the hook path. */
std::string install_push_guard(const PushGuardInstall& options);

/** shellQuote of push-guard.mjs. */
std::string shell_quote(const std::string& value);

} // namespace revisor::cli
