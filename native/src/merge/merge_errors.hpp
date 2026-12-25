// Domain: service-bootstrap
// The error classes of src/errors.mjs that the merge path throws and catches by kind. Each is a
// worker::WorkspaceError whose name() is the JS class name, so the existing catch sites and the
// parity protocols report them unchanged.
#pragma once

#include "common/failure_code.hpp"
#include "worker/workspace.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::merge {

using worker::WorkspaceError;

/** new RevisorError(message). */
[[noreturn]] inline void throw_revisor_error(const std::string& message) {
    throw WorkspaceError(message, std::nullopt, "RevisorError");
}

/** MergeConflictError: the head does not land on the current base; carries the unmerged paths. */
class MergeConflictError : public WorkspaceError {
public:
    MergeConflictError(const std::string& message, std::vector<std::string> conflicted_paths)
        : WorkspaceError(message, std::nullopt, "MergeConflictError", failure_code::merge_conflict), conflicted_paths_(std::move(conflicted_paths)) {}
    [[nodiscard]] const std::vector<std::string>& conflicted_paths() const noexcept { return conflicted_paths_; }

private:
    std::vector<std::string> conflicted_paths_;
};

/** StaleReviewError: the head's diff changed after the review; carries the head that was judged. */
class StaleReviewError : public WorkspaceError {
public:
    StaleReviewError(const std::string& message, std::optional<std::string> head_sha)
        : WorkspaceError(message, std::nullopt, "StaleReviewError", failure_code::stale_review), head_sha_(std::move(head_sha)) {}
    [[nodiscard]] const std::optional<std::string>& head_sha() const noexcept { return head_sha_; }

private:
    std::optional<std::string> head_sha_;
};

/** BaseMovedError: GitHub's base moved independently of the local one. */
class BaseMovedError : public WorkspaceError {
public:
    explicit BaseMovedError(const std::string& message) : WorkspaceError(message, std::nullopt, "BaseMovedError", failure_code::base_moved) {}
};

} // namespace revisor::merge
