// Domain: local-pr-lifecycle
#include "cli/cloud_build_result.hpp"

#include "cli/cloud_build.hpp"
#include "cli/cloud_build_request.hpp"
#include "cli/cloud_build_support.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "lapilli/crypto.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <ctime>
#include <limits>

namespace revisor::cli::cloud_build {
namespace {

constexpr const char* kResultSchema = "revisor.cloud-build.result/1";
constexpr const char* kGuarantee = "executor-reported";

std::vector<std::string> environment_mismatches(const Json& required, const Json& actual) {
    std::vector<std::string> mismatches;
    const auto field = [](const Json& object, std::string_view a, std::string_view b = {}) -> const Json* {
        const Json* value = js::get(&object, a);
        return b.empty() ? value : (value == nullptr ? nullptr : js::get(value, b));
    };
    if (!js::strict_equals(field(required, "os"), field(actual, "os"))) mismatches.push_back("os");
    if (!js::strict_equals(field(required, "arch"), field(actual, "arch"))) mismatches.push_back("arch");
    const Json* required_name = field(required, "toolchain", "name");
    const Json* actual_name = field(actual, "toolchain", "name");
    if (!is_string(required_name) || !is_string(actual_name)
        || js::to_lower_case(str(required_name)) != js::to_lower_case(str(actual_name))) {
        mismatches.push_back("toolchain.name");
    }
    if (!js::strict_equals(field(required, "toolchain", "version"), field(actual, "toolchain", "version"))) {
        mismatches.push_back("toolchain.version");
    }
    const Json* required_cmake = field(required, "cmake");
    if (required_cmake != nullptr && !js::strict_equals(required_cmake, field(actual, "cmake"))) mismatches.push_back("cmake");
    return mismatches;
}

bool is_status(const Json* value) {
    return js::equals(value, "passed") || js::equals(value, "failed") || js::equals(value, "not_executed");
}

Json non_negative_integer(const Json* value, const std::string& label) {
    if (!is_integer(value) || value->get<double>() < 0) fail(label + " must be a non-negative integer.");
    return *value;
}

Json parse_test_result(const Json& value, std::size_t index) {
    const std::string prefix = "tests[" + std::to_string(index) + "]";
    const Json* name = js::truthy(&value) ? js::get(&value, "name") : nullptr;
    if (!js::truthy(&value) || !is_string(name) || js::trim(str(name)).empty()) fail(prefix + ".name is required.");
    const Json* status = js::get(&value, "status");
    if (!is_status(status)) fail(prefix + ".status is invalid.");
    const Json* exit_code = js::get(&value, "exitCode");
    if (exit_code != nullptr && !is_integer(exit_code)) fail(prefix + ".exitCode must be an integer.");
    Json out = Json::object();
    out["name"] = js::trim(str(name));
    out["status"] = *status;
    if (exit_code != nullptr) out["exitCode"] = *exit_code;
    const Json* duration = js::get(&value, "durationMs");
    if (duration != nullptr) out["durationMs"] = non_negative_integer(duration, prefix + ".durationMs");
    return out;
}

Json parse_result(const Json& value) {
    if (!js::truthy(&value) || !(value.is_object() || value.is_array())) fail("result must be an object.");
    if (!js::equals(js::get(&value, "schema"), kResultSchema)) fail(std::string("result.schema must be ") + kResultSchema + ".");
    for (const char* key : {"requestId", "shardId", "headSha", "requestDigest", "nonce"}) {
        const Json* field = js::get(&value, key);
        if (!is_string(field) || str(field).empty()) fail(std::string("result.") + key + " is required.");
    }
    const Json* status = js::get(&value, "status");
    if (!is_status(status)) fail("result.status must be passed, failed or not_executed.");
    const Json* exit_code = js::get(&value, "exitCode");
    if (!js::equals(status, "not_executed") && !is_integer(exit_code)) {
        fail("result.exitCode is required unless the shard was not executed.");
    }
    if (exit_code != nullptr && !exit_code->is_null() && !is_integer(exit_code)) fail("result.exitCode must be an integer.");
    const Json* tests = js::get(&value, "tests");
    if (!js::is_array(tests)) fail("result.tests must be an array.");
    const Json* log = js::get(&value, "log");
    const Json* log_file = js::truthy(log) ? js::get(log, "file") : nullptr;
    const Json* log_sha = js::truthy(log) ? js::get(log, "sha256") : nullptr;
    if (!js::truthy(log) || !is_string(log_file) || !is_id(str(log_file), 120)
        || !is_hex(js::nullish(log_sha) ? std::string() : regex_input(log_sha), 64)) {
        fail("result.log needs a plain file name and sha256.");
    }
    Json out = Json::object();
    for (const char* key : {"schema", "requestId", "shardId", "headSha", "requestDigest", "nonce", "status"})
        out[key] = *js::get(&value, key);
    out["exitCode"] = is_integer(exit_code) ? *exit_code : Json(nullptr);
    out["durationMs"] = non_negative_integer(js::get(&value, "durationMs"), "result.durationMs");
    out["startedAt"] = iso_time(js::get(&value, "startedAt"), "result.startedAt");
    out["finishedAt"] = iso_time(js::get(&value, "finishedAt"), "result.finishedAt");
    out["environment"] = parse_environment(js::get(&value, "environment"), "result.environment");
    Json parsed_tests = Json::array();
    std::size_t index = 0;
    for (const Json& test : *tests) parsed_tests.push_back(parse_test_result(test, index++));
    out["tests"] = parsed_tests;
    Json parsed_log = Json::object();
    parsed_log["file"] = *log_file;
    parsed_log["sha256"] = *log_sha;
    parsed_log["size"] = non_negative_integer(js::get(log, "size"), "result.log.size");
    out["log"] = parsed_log;
    return out;
}

double date_parse(const Json* value) {
    if (!is_string(value)) return std::numeric_limits<double>::quiet_NaN();
    const auto parsed = parse_iso_time(str(value));
    return parsed ? *parsed : std::numeric_limits<double>::quiet_NaN();
}

std::vector<std::string> sorted_names(const Json* list) {
    std::vector<std::string> names;
    if (list != nullptr && list->is_array())
        for (const Json& item : *list) names.push_back(regex_input(&item));
    std::stable_sort(names.begin(), names.end(), utf16_less);
    return names;
}

Json outcome_of(const Json& result) {
    Json out = Json::object();
    if (js::equals(js::get(&result, "status"), "not_executed")) {
        out["classification"] = "not_executed";
        return out;
    }
    bool any_failed = false;
    for (const Json& test : result.at("tests")) {
        if (!js::equals(js::get(&test, "status"), "passed")) any_failed = true;
        const Json* exit_code = js::get(&test, "exitCode");
        if (exit_code != nullptr && exit_code->get<double>() != 0) any_failed = true;
    }
    const Json& exit_code = result.at("exitCode");
    if (!exit_code.is_number() || exit_code.get<double>() != 0) any_failed = true;
    const bool passed = js::equals(js::get(&result, "status"), "passed");
    if (passed && any_failed) return rejected("inconsistent_status", "status passed with a failing test or non-zero exit");
    out["classification"] = passed ? "passed" : "failed";
    return out;
}

} // namespace

bool accepted_classification(const Json* value) {
    return js::equals(value, "passed") || js::equals(value, "failed") || js::equals(value, "not_executed");
}

Json rejected(const std::string& reason, const std::string& detail) {
    Json out = Json::object();
    out["classification"] = "rejected";
    out["reason"] = reason;
    if (!detail.empty()) out["detail"] = detail;
    return out;
}

Json classify_result(const Json& raw, const Json* request, const std::optional<std::string>& log_bytes,
                     const std::vector<const Json*>& prior) {
    Json result;
    try {
        result = parse_result(raw);
    } catch (const CliError& error) {
        Json out = Json::object();
        out["classification"] = "invalid";
        out["reason"] = "invalid_shape";
        out["detail"] = error.what();
        return out;
    }
    const std::string result_digest = digest_of(result);
    Json base = Json::object();
    base["requestId"] = result["requestId"];
    base["shardId"] = result["shardId"];
    base["headSha"] = result["headSha"];
    base["resultDigest"] = result_digest;
    base["guarantee"] = kGuarantee;
    const auto decide = [&](const Json& verdict) {
        Json out = base;
        js::spread_into(out, verdict);
        return out;
    };
    if (request == nullptr) return decide(rejected("unknown_request"));
    if (str(&result["requestDigest"]) != digest_of(*request)) return decide(rejected("request_digest_mismatch"));
    if (!js::strict_equals(&result["nonce"], js::get(request, "nonce"))
        || !js::strict_equals(&result["shardId"], js::get(request, "shardId"))) {
        return decide(rejected("nonce_mismatch"));
    }
    if (!js::strict_equals(&result["headSha"], js::get(request, "headSha"))) return decide(rejected("head_mismatch"));
    const Json* required_environment = js::get(request, "environment");
    const std::vector<std::string> mismatches =
        environment_mismatches(required_environment == nullptr ? Json::object() : *required_environment, result["environment"]);
    if (!mismatches.empty()) {
        std::string detail;
        for (std::size_t i = 0; i < mismatches.size(); ++i) detail += (i ? "," : "") + mismatches[i];
        return decide(rejected("environment_mismatch", detail));
    }
    if (!log_bytes) return decide(rejected("log_missing"));
    const std::string log_sha256 = lapilli::crypto::sha256_hex(*log_bytes);
    const Json log_sha_json(log_sha256);
    if (!js::strict_equals(&result["log"]["sha256"], &log_sha_json) || static_cast<double>(log_bytes->size()) != result["log"]["size"].get<double>()) {
        return decide(rejected("log_hash_mismatch"));
    }
    const double finished = date_parse(&result["finishedAt"]);
    if (finished > date_parse(js::get(request, "expiresAt")) || finished < date_parse(js::get(request, "issuedAt"))
        || date_parse(&result["startedAt"]) > finished) {
        return decide(rejected("stale"));
    }
    Json result_names = Json::array();
    for (const Json& test : result["tests"]) result_names.push_back(test["name"]);
    if (sorted_names(&result_names) != sorted_names(js::get(request, "tests"))
        || !js::is_array(js::get(request, "tests"))) {
        return decide(rejected("test_set_mismatch"));
    }
    for (const Json* record : prior) {
        if (!accepted_classification(js::get(record, "classification"))) continue;
        Json verdict = Json::object();
        if (js::equals(js::get(record, "resultDigest"), result_digest) && js::equals(js::get(record, "logSha256"), log_sha256)) {
            verdict["classification"] = "duplicate";
            verdict["reason"] = "identical";
            return decide(verdict);
        }
        return decide(rejected("conflicting_duplicate"));
    }
    Json verdict = outcome_of(result);
    if (const Json* run_id = js::get(request, "runId")) verdict["runId"] = *run_id;
    verdict["status"] = result["status"];
    verdict["exitCode"] = result["exitCode"];
    verdict["durationMs"] = result["durationMs"];
    verdict["logSha256"] = log_sha256;
    verdict["environment"] = result["environment"];
    return decide(verdict);
}

} // namespace revisor::cli::cloud_build
