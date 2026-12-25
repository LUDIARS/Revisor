// Domain: local-pr-lifecycle
// @spec SPEC-NATIVE-FUZZ
// The result.json that an external executor leaves in the exchange directory.
#include "cli/cloud_build.hpp"
#include "cli/cloud_build_result.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "lapilli/crypto.hpp"

namespace {

namespace js = revisor::js;
using revisor::cli::Json;
namespace cloud_build = revisor::cli::cloud_build;

bool is(const Json& verdict, std::string_view classification) { return verdict.value("classification", "") == classification; }

/** The request this result would answer, so that the checks after the digest are reached too. */
Json request_for(const Json& result) {
    Json request = Json::object();
    for (const char* key : {"nonce", "shardId", "headSha", "environment"})
        if (const Json* value = js::get(&result, key)) request[key] = *value;
    request["issuedAt"] = "2000-01-01T00:00:00Z";
    request["expiresAt"] = "2100-01-01T00:00:00Z";
    request["tests"] = Json::array();
    if (const Json* tests = js::get(&result, "tests"); js::is_array(tests))
        for (const Json& test : *tests)
            if (const Json* name = test.is_object() ? js::get(&test, "name") : nullptr) request["tests"].push_back(*name);
    return request;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    const std::string text = fuzz::text_of(data, size);
    Json result;
    if (fuzz::refuses<cli::CliError, js::ThrownError>([&] { result = cli::parse_js_json(text); })) return 0;
    const Json alone = cloud_build::classify_result(result, nullptr, std::nullopt, {});
    fuzz::require(is(alone, "invalid") || is(alone, "rejected"), "a result without a request is never accepted");
    if (!result.is_object()) return 0;

    const Json request = request_for(result);
    result["requestDigest"] = cloud_build::digest_of(request);
    result["log"] = Json{{"file", "log.txt"}, {"sha256", lapilli::crypto::sha256_hex(text)}, {"size", text.size()}};
    const Json verdict = cloud_build::classify_result(result, &request, text, {});
    if (!cloud_build::accepted_classification(js::get(&verdict, "classification"))) return 0;
    const Json again = cloud_build::classify_result(result, &request, text, {&verdict});
    fuzz::require(is(again, "duplicate"), "the same result twice is a duplicate");
    return 0;
}
