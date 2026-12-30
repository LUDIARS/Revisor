// Domain: service-bootstrap
// The small stage 2c commands: `release` (src/release-local-command.mjs), `repo notify`
// (src/repository-notify-command.mjs) and `version show` / `version set` (src/local-version.mjs).
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>

namespace revisor::cli {

/** runManualReleaseCommand; nullopt when `args` is not a release command. */
std::optional<int> run_release_command(const Args& args, const Env& env, const Io& io);
/** runRepositoryNotifyCommand; nullopt when `args` is not `repo notify`. */
std::optional<int> run_repository_notify_command(const Args& args, const Env& env, const Io& io);

/** readLocalVersion(rootPath, { allowUninitialized }). */
std::string read_local_version(const std::string& root_path, bool allow_uninitialized);
/** prepareLocalVersionFile(rootPath): the version (or "uninitialized"), marking the file skip-worktree. */
std::string prepare_local_version_file(const std::string& root_path);
/** writeLocalVersion(rootPath, tag). */
std::string write_local_version(const std::string& root_path, const std::string& tag);

/** normalizeLocalVersion(value, { allowUninitialized }). Throws CliError. */
std::string normalize_local_version(const std::string& value, bool allow_uninitialized);

} // namespace revisor::cli
