// Domain: local-workspace
// withFileLock of src/file-lock.mjs: a process-wide lock held as the directory `<path>.lock` with an
// owner.json ({ pid, token, label, at }). A lock whose owner process is gone (or whose owner file is
// unreadable for over two minutes) is reclaimed; waiting is bounded (60 s by default).
#pragma once

#include <chrono>
#include <functional>
#include <string>

namespace revisor::cli {

/** Runs `run` while holding the lock for `path`, and always releases it. */
void with_file_lock(const std::string& path, const std::function<void()>& run, const std::string& label = "revisor",
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(60000));

/** isLockHeld: whether a live owner holds the lock for `path` (neither takes nor reclaims it). */
bool is_lock_held(const std::string& path);

/** tryAcquireLock: the release function, or an empty function when another live owner holds it. */
std::function<void()> try_acquire_lock(const std::string& path, const std::string& label = "revisor");

/** crypto.randomUUID(): a version 4 UUID. */
std::string new_random_uuid();

} // namespace revisor::cli
