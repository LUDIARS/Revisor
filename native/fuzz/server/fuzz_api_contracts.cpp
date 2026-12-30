// Domain: local-pr-lifecycle
// @spec SPEC-NATIVE-FUZZ
// The bodies the local API takes: submissions, retries, registrations, verifications.
#include "common/js_json.hpp"
#include "common/js_value.hpp"
#include "fuzz_support.hpp"
#include "logic/local_contracts.hpp"
#include "server/contracts.hpp"

#include <array>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    using Contract = lapilli::Json (*)(const lapilli::Json*);
    static constexpr std::array<Contract, 17> kContracts{
        logic::validate_repository_registration, logic::validate_pull_request_submission, logic::validate_fast_lane_promotion,
        logic::validate_review_retry, logic::validate_external_verification, logic::repository_notify,
        server::validate_merge_options, server::validate_bypass_merge, server::validate_force_retry,
        server::validate_bypass_reviewed, server::validate_workflow_change, server::validate_publish_pending,
        server::validate_push_guard_record, server::validate_handoff_creation, server::validate_handoff_transition,
        server::validate_version_initialization, server::validate_manual_release};
    const std::string text = fuzz::text_of(data, size);
    lapilli::Json body;
    if (fuzz::refuses<js::ThrownError>([&] { body = js::parse_json(text); })) return 0;
    for (const Contract contract : kContracts) {
        fuzz::refuses<js::ThrownError>([&] { static_cast<void>(contract(&body)); });
    }
    return 0;
}
