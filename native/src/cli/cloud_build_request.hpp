// Domain: local-pr-lifecycle
// A build request: src/cloud-build/input-policy.mjs, environment.mjs, input-manifest.mjs and request.mjs.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::cli::cloud_build {

struct ManifestEntry {
    std::string path;
    double size = 0;
    std::string sha256;
    std::string git_blob;
    std::string absolute;
};

struct RequestParams {
    std::string pull_request_id;
    double pull_request_number = 0;
    std::string repository;
    std::string head_sha;
    std::string run_id;
    double shard_index = 0;
    double shard_count = 0;
    std::vector<std::string> tests;
    Json environment;
    std::vector<ManifestEntry> inputs;
    std::optional<double> ttl_hours;
};

/** parseEnvironment(value, label): the normalized environment. Fails on anything else. */
Json parse_environment(const Json* value, const std::string& label);
/** The files a request transfers, as they are at head_sha in the repository. */
std::vector<ManifestEntry> build_input_manifest(const std::string& repo, const std::string& head_sha,
                                                const std::vector<std::string>& paths);
Json build_request(const RequestParams& params, double now);

} // namespace revisor::cli::cloud_build
