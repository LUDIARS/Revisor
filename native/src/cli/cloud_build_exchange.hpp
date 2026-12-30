// Domain: local-pr-lifecycle
// The exchange directory and its ledger: src/cloud-build/exchange-files.mjs and ledger.mjs.
#pragma once

#include "cli/cloud_build_request.hpp"
#include "cli/context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace revisor::cli::cloud_build {

struct Received {
    Json raw;
    std::optional<std::string> log_bytes;
    std::optional<std::string> log_name;
};

std::string write_outbox(const std::string& exchange, const Json& request, const std::vector<ManifestEntry>& inputs);
std::optional<Json> load_request(const std::string& exchange, const std::string& request_id);
std::vector<Json> load_all_requests(const std::string& exchange);
Received read_result_dir(const std::string& result_dir);
std::string archive_result(const std::string& exchange, const std::optional<std::string>& request_id, const Received& received);
std::vector<Json> read_ledger(const std::string& exchange);
void append_ledger(const std::string& exchange, const Json& record);
/** The state of a run over its shards, from the requests and the ledger. */
Json summarize_run(const std::vector<Json>& records, const std::vector<Json>& requests, const std::string& run_id,
                   const std::string& head_sha);

} // namespace revisor::cli::cloud_build
