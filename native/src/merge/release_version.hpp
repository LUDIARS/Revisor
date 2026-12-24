// Domain: remote-publication
// Release versions and their notes (stage 5e):
//   src/release-version.mjs  canonical vMAJOR.MINOR.PATCH tags and the human-selected next release
//   src/release-notes.mjs    the GitHub Release body for an automatic or a manual release
//   src/version-root.mjs     which checkout holds .revisor-version
#pragma once

#include "lapilli/json.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::merge {

using lapilli::Json;

/** isReleaseTag(tag). */
bool is_release_tag(const std::string& tag);
/** latestReleaseTag(tags): the highest canonical tag, or nullopt. */
std::optional<std::string> latest_release_tag(const std::vector<std::string>& tags);
/** nextManualReleaseTag(currentVersion, kind). Throws js::ThrownError("Error", …). */
std::string next_manual_release_tag(const std::string& current_version, const std::string& kind);
/** classifyReleaseKind(previousTag, nextTag): initial, major, minor or patch. Throws Error. */
std::string classify_release_kind(const std::optional<std::string>& previous_tag, const std::string& next_tag);

struct ReleaseSelection {
    std::optional<std::string> tag;
    std::string kind;  // none, initial, major, minor
};
/** selectReleaseTag({ releasedTags, localVersion }). Throws Error. */
ReleaseSelection select_release_tag(const std::vector<std::string>& released_tags, const std::string& local_version);

struct ReleaseChange {
    std::string sha;
    std::string subject;
};
/** composeReleaseNotes({ repository, tag, previousTag, kind, changes }). Throws TypeError. */
std::string compose_release_notes(const std::string& repository, const std::optional<std::string>& tag,
                                  const std::optional<std::string>& previous_tag, const std::string& kind,
                                  const std::vector<ReleaseChange>& changes);

struct ManualReleaseNotes {
    std::string title;
    std::string body;
    std::string repository;
    std::string current_version;
    std::string tag;
    std::optional<std::string> previous_tag;
    std::string kind;
    std::string commit_sha;
};
/** composeManualReleaseNotes(...). Throws TypeError. */
std::string compose_manual_release_notes(const ManualReleaseNotes& input);

/** resolveVersionRootPath(repository): registeredRootPath when present, else rootPath. Throws TypeError. */
std::string resolve_version_root_path(const Json& repository);

} // namespace revisor::merge
