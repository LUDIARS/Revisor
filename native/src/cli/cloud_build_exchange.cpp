// Domain: local-pr-lifecycle
#include "cli/cloud_build_exchange.hpp"

#include "cli/cloud_build_request.hpp"
#include "cli/cloud_build_result.hpp"
#include "cli/cloud_build_support.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "lapilli/fs.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <limits>
#include <system_error>

namespace revisor::cli::cloud_build {
namespace {

namespace stdfs = std::filesystem;

std::string safe_id(const std::string& request_id) {
    if (!is_id(request_id, 120)) fail("request id is not a safe file name.");
    return request_id;
}

double shard_index(const Json& request) {
    const Json* shard = js::get(&request, "shard");
    return shard == nullptr ? std::numeric_limits<double>::quiet_NaN() : js::to_number(js::get(shard, "index"));
}

} // namespace

std::string write_outbox(const std::string& exchange, const Json& request, const std::vector<ManifestEntry>& inputs) {
    const std::string id = safe_id(str(&request["requestId"]));
    const std::string outbox = node_path::join({exchange, "outbox", id});
    if (exists(node_path::join({exchange, "requests", id + ".json"}))) fail("request " + id + " already exists.");
    for (const ManifestEntry& input : inputs) {
        std::vector<std::string> parts{outbox, "inputs"};
        for (const std::string& segment : split(input.path, '/')) parts.push_back(segment);
        const std::string target = node_path::join(parts);
        mkdir_recursive(node_path::join({target, ".."}));
        write_bytes(target, read_bytes(input.absolute));
    }
    const std::string text = lapilli::json::stringify(request, 2) + "\n";
    write_bytes(node_path::join({outbox, "request.json"}), text);
    mkdir_recursive(node_path::join({exchange, "requests"}));
    write_bytes(node_path::join({exchange, "requests", id + ".json"}), text);
    return outbox;
}

std::optional<Json> load_request(const std::string& exchange, const std::string& request_id) {
    if (!is_id(request_id, 120)) return std::nullopt;
    const std::string path = node_path::join({exchange, "requests", request_id + ".json"});
    if (!exists(path)) return std::nullopt;
    return parse_js_json(read_text_file(path));
}

std::vector<Json> load_all_requests(const std::string& exchange) {
    const std::string dir = node_path::join({exchange, "requests"});
    std::vector<Json> requests;
    if (!exists(dir)) return requests;
    for (const std::string& name : read_dir(dir)) {
        if (!ends_with(name, ".json")) continue;
        requests.push_back(parse_js_json(read_text_file(node_path::join({dir, name}))));
    }
    return requests;
}

Received read_result_dir(const std::string& result_dir) {
    Received received;
    received.raw = parse_js_json(read_text_file(node_path::join({result_dir, "result.json"})));
    const Json* log = (received.raw.is_object() || received.raw.is_array()) ? js::get(&received.raw, "log") : nullptr;
    const Json* name = log != nullptr && (log->is_object() || log->is_array()) ? js::get(log, "file") : nullptr;
    if (is_string(name) && is_id(str(name), 120)) {
        received.log_name = str(name);
        const std::string log_path = node_path::join({result_dir, str(name)});
        if (exists(log_path)) received.log_bytes = read_bytes(log_path);
    }
    return received;
}

std::string archive_result(const std::string& exchange, const std::optional<std::string>& request_id, const Received& received) {
    const std::string base =
        node_path::join({exchange, "results", request_id && is_id(*request_id, 120) ? *request_id : std::string("_unknown")});
    mkdir_recursive(base);
    const std::string slot = node_path::join({base, std::to_string(read_dir(base).size() + 1)});
    std::error_code code;
    if (!stdfs::create_directory(lapilli::fs::from_utf8(slot), code) || code) fail("EEXIST: file already exists, mkdir '" + slot + "'");
    write_bytes(node_path::join({slot, "result.json"}), lapilli::json::stringify(received.raw, 2) + "\n");
    if (received.log_bytes && received.log_name) write_bytes(node_path::join({slot, *received.log_name}), *received.log_bytes);
    return slot;
}

std::vector<Json> read_ledger(const std::string& exchange) {
    const std::string path = node_path::join({exchange, "ledger.jsonl"});
    std::vector<Json> records;
    if (!exists(path)) return records;
    std::size_t index = 0;
    for (const std::string& line : split(read_text_file(path), '\n')) {
        if (js::trim(line).empty()) continue;
        ++index;
        try {
            records.push_back(parse_js_json(line));
        } catch (const std::exception&) {
            fail("ledger line " + std::to_string(index) + " is not valid JSON.");
        }
    }
    return records;
}

void append_ledger(const std::string& exchange, const Json& record) {
    const std::string path = node_path::join({exchange, "ledger.jsonl"});
    mkdir_recursive(node_path::dirname(path));
    try {
        lapilli::fs::append_file(lapilli::fs::from_utf8(path), lapilli::json::stringify(record) + "\n", false);
    } catch (const std::exception&) {
        fail("EACCES: permission denied, open '" + path + "'");
    }
}

Json summarize_run(const std::vector<Json>& records, const std::vector<Json>& requests, const std::string& run_id,
                   const std::string& head_sha) {
    std::vector<const Json*> shards;
    for (const Json& request : requests)
        if (js::equals(js::get(&request, "runId"), run_id) && js::equals(js::get(&request, "headSha"), head_sha)) {
            shards.push_back(&request);
        }
    Json out = Json::object();
    out["runId"] = run_id;
    out["headSha"] = head_sha;
    if (shards.empty()) {
        out["state"] = "unknown";
        out["shards"] = Json::array();
        return out;
    }
    std::stable_sort(shards.begin(), shards.end(), [](const Json* left, const Json* right) {
        const double difference = shard_index(*left) - shard_index(*right);
        return difference < 0;  // NaN compares as equal
    });
    Json rows = Json::array();
    std::vector<std::string> outcomes;
    for (const Json* request : shards) {
        std::string outcome = "missing";
        for (const Json& record : records) {
            if (js::strict_equals(js::get(&record, "requestId"), js::get(request, "requestId"))
                && accepted_classification(js::get(&record, "classification"))) {
                outcome = str(js::get(&record, "classification"));
                break;
            }
        }
        Json row = Json::object();
        if (const Json* shard_id = js::get(request, "shardId")) row["shardId"] = *shard_id;
        if (const Json* request_id = js::get(request, "requestId")) row["requestId"] = *request_id;
        row["outcome"] = outcome;
        rows.push_back(row);
        outcomes.push_back(outcome);
    }
    const Json* first_shard = js::get(shards[0], "shard");
    const Json* expected = first_shard == nullptr ? nullptr : js::get(first_shard, "count");
    std::string state = "complete";
    if (std::find(outcomes.begin(), outcomes.end(), "failed") != outcomes.end()) {
        state = "failed";
    } else if (static_cast<double>(rows.size()) < js::to_number(expected)
               || std::any_of(outcomes.begin(), outcomes.end(), [](const std::string& o) { return o != "passed"; })) {
        state = "partial";
    }
    out["state"] = state;
    if (expected != nullptr) out["expectedShards"] = *expected;
    out["shards"] = rows;
    return out;
}

} // namespace revisor::cli::cloud_build
