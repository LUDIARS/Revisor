// Domain: local-pr-lifecycle
#include "cli/cloud_build.hpp"

#include "cli/cloud_build_exchange.hpp"
#include "cli/cloud_build_request.hpp"
#include "cli/cloud_build_result.hpp"
#include "cli/cloud_build_support.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/node_path.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <ctime>
#include <tuple>

namespace revisor::cli {
namespace cloud_build {
namespace {

std::string required(const Args& args, const std::string& name) {
    const auto value = option(args, name);
    if (!value) fail(name + " is required.");
    return *value;
}

std::vector<std::string> repeated(const Args& args, const std::string& name) {
    std::vector<std::string> values;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] != name) continue;
        if (i + 1 >= args.size() || starts_with(args[i + 1], "--")) fail(name + " needs a value.");
        values.push_back(args[i + 1]);
    }
    return values;
}

std::pair<double, double> parse_shard_option(const std::string& value) {
    const std::size_t slash = value.find('/');
    const auto digits_only = [](std::string_view text) { return !text.empty() && all_of(text, digit); };
    if (slash == std::string::npos || !digits_only(std::string_view(value).substr(0, slash))
        || !digits_only(std::string_view(value).substr(slash + 1))) {
        fail("--shard must be <index>/<count> (index starts at 0).");
    }
    return {number_of_text(value.substr(0, slash)), number_of_text(value.substr(slash + 1))};
}

Json parse_toolchain(const std::string& value) {
    const std::size_t at = value.rfind('@');
    if (at == std::string::npos || at == 0 || at == value.size() - 1) fail("--toolchain must be <name>@<version>.");
    Json out = Json::object();
    out["name"] = value.substr(0, at);
    out["version"] = value.substr(at + 1);
    return out;
}

void print(const Io& io, const Json& body) { io.out << lapilli::json::stringify(body, 2) << "\n"; }

int request_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const std::string repo = node_path::resolve({required(args, "--repo")});
    const std::string head_sha = required(args, "--head");
    const auto cmake = option(args, "--cmake");
    const auto ttl = option(args, "--ttl-hours");
    const std::vector<ManifestEntry> inputs = build_input_manifest(repo, head_sha, repeated(args, "--input"));
    RequestParams params;
    params.pull_request_id = required(args, "--pr");
    params.pull_request_number = number_of_text(required(args, "--number"));
    params.repository = required(args, "--repository");
    params.head_sha = head_sha;
    params.run_id = required(args, "--run");
    std::tie(params.shard_index, params.shard_count) = parse_shard_option(required(args, "--shard"));
    params.tests = repeated(args, "--test");
    params.environment = Json::object();
    params.environment["os"] = required(args, "--os");
    params.environment["arch"] = required(args, "--arch");
    params.environment["toolchain"] = parse_toolchain(required(args, "--toolchain"));
    if (cmake) params.environment["cmake"] = *cmake;
    params.inputs = inputs;
    if (ttl) params.ttl_hours = number_of_text(*ttl);
    const Json request = build_request(params, static_cast<double>(js::now_millis()));
    const std::string outbox = write_outbox(exchange, request, inputs);
    Json body = Json::object();
    body["requestId"] = request["requestId"];
    body["requestDigest"] = digest_of(request);
    body["outbox"] = outbox;
    body["inputs"] = request["inputs"].size();
    body["expiresAt"] = request["expiresAt"];
    print(io, body);
    return 0;
}

int ingest_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const Received received = read_result_dir(node_path::resolve({required(args, "--result")}));
    const Json* raw_id = (received.raw.is_object() || received.raw.is_array()) ? js::get(&received.raw, "requestId") : nullptr;
    const std::optional<std::string> request_id = is_string(raw_id) ? std::optional<std::string>(str(raw_id)) : std::nullopt;
    const std::vector<Json> ledger = read_ledger(exchange);
    std::vector<const Json*> prior;
    for (const Json& record : ledger) {
        const Json* id = (record.is_object() || record.is_array()) ? js::get(&record, "requestId") : nullptr;
        if (request_id ? js::equals(id, *request_id) : (id != nullptr && id->is_null())) prior.push_back(&record);
    }
    const std::optional<Json> request = request_id && !request_id->empty() ? load_request(exchange, *request_id) : std::nullopt;
    const Json verdict = classify_result(received.raw, request ? &*request : nullptr, received.log_bytes, prior);
    const std::string archived_at = archive_result(exchange, request_id, received);
    Json record = Json::object();
    record["recordedAt"] = js::iso_now();
    js::spread_into(record, verdict);
    record["archivedAt"] = archived_at;
    const Json* classification = js::get(&verdict, "classification");
    if (!js::equals(classification, "duplicate")) append_ledger(exchange, record);
    print(io, record);
    return js::equals(classification, "invalid") || js::equals(classification, "rejected") ? 2 : 0;
}

int status_command(const Args& args, const Io& io) {
    const std::string exchange = node_path::resolve({required(args, "--exchange")});
    const std::vector<Json> records = read_ledger(exchange);
    const std::vector<Json> requests = load_all_requests(exchange);
    const std::string run_id = required(args, "--run");
    const std::string head_sha = required(args, "--head");
    print(io, summarize_run(records, requests, run_id, head_sha));
    return 0;
}

} // namespace
} // namespace cloud_build

std::optional<int> run_cloud_build_command(const Args& args, const Env&, const Io& io) {
    if (args.empty() || args[0] != "cloud-build") return std::nullopt;
    const std::string sub = args.size() > 1 ? args[1] : std::string();
    const Args rest(args.begin() + std::min<std::size_t>(2, args.size()), args.end());
    if (args.size() > 1 && sub == "request") return cloud_build::request_command(rest, io);
    if (args.size() > 1 && sub == "ingest") return cloud_build::ingest_command(rest, io);
    if (args.size() > 1 && sub == "status") return cloud_build::status_command(rest, io);
    throw CliError("usage: revisor cloud-build <request|ingest|status> ...");
}

} // namespace revisor::cli
