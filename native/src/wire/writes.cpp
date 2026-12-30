// Domain: service-link
#include "wire/writes.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "logic/local_contracts.hpp"
#include "wire/failures.hpp"
#include "wire/params.hpp"

#include <utility>

namespace revisor::wire {
namespace {

using Record = lapilli::Json;
using portus::Json;

constexpr std::size_t kWritesAtOnce = 64;
constexpr std::size_t kMaxReason = 4096;

/** What a service refuses with a code goes to the caller with its number. */
Record attempt(const std::function<Record()>& write) {
    try {
        return write();
    } catch (const js::ThrownError& error) {
        const KnownFailure* found = known_failure(error.code());
        if (found == nullptr) throw;
        throw Refused(found->number, false, error.what());
    }
}

Json promote(const WriteSources& sources, const Json& params) {
    known_members(params, {"localPrId", "sessionId"});
    const std::string id = required_text(params, "localPrId", 96);
    const std::optional<std::string> session_id = optional_text(params, "sessionId", 128);
    const Record promoted = attempt([&] { return sources.promote(id, session_id); });
    return Json::object({{"reviewLane", text_of(promoted, "reviewLane")}});
}

Json close(const WriteSources& sources, const Json& params) {
    known_members(params, {"localPrId", "reason"});
    const std::string id = required_text(params, "localPrId", 96);
    const std::string reason = required_text(params, "reason", kMaxReason);
    const Record closed = attempt([&] { return sources.close(id, reason); });
    return Json::object({{"prStatus", text_of(closed, "status")}});
}

/** Refuses a verification that the pull request, as it is now, cannot take. */
void look_at(const Record& record, const std::string& head_sha) {
    const std::string status = text_of(record, "status");
    if (status == "merged") throw Refused(ErrorCode::PrAlreadyMerged, false, "the pull request is merged");
    if (status != "open") throw Refused(ErrorCode::PrNotOpen, false, "the pull request is not open");
    if (text_of(record, "headSha") != head_sha) throw Refused(ErrorCode::StaleReview, false, "the pull request has another head");
}

Json receipt(const Record& record) {
    const Record* current = js::get(js::get(js::get(&record, "decision"), "externalVerification"), "current");
    return Json::object({{"recordedAt", text_of(*js::get(&record, "externalVerification"), "recordedAt")},
                         {"current", current != nullptr && js::truthy(current)}});
}

Json record_verification(const WriteSources& sources, const ReadSources& reads, const Json& params) {
    known_members(params, {"localPrId", "number", "source", "headSha", "runId", "decision", "by", "at", "summary", "bundle", "reportUrl", "note"});
    const Record record = named_pull_request(reads, params);
    Record verification;
    try {
        const Record body = from_wire(params);
        verification = logic::validate_external_verification(&body);
    } catch (const js::ThrownError& error) {
        refuse_params(error.what());
    }
    const std::string head_sha = text_of(verification, "headSha");
    look_at(record, head_sha);
    // The same run again: what is recorded stays, and so does its time.
    if (const Record* known = js::get(&record, "externalVerification"); known != nullptr && known->is_object()) {
        Record given = *known;
        given.erase("recordedAt");
        if (given == verification) return receipt(record);
    }
    const std::string id = text_of(record, "id");
    try {
        return receipt(attempt([&] { return sources.record_verification(id, verification); }));
    } catch (const Refused&) {
        throw;
    } catch (const std::exception&) {
        // It may have changed since it was looked at.
        const Record now = reads.pull_request(id);
        if (!now.is_object()) throw Refused(ErrorCode::LocalPrNotFound, false, "the pull request was not found");
        look_at(now, head_sha);
        throw;
    }
}

} // namespace

std::vector<celeritas::Operation> write_operations(WriteSources sources, const ReadSources& reads, Crew& crew, const Log& log) {
    std::vector<celeritas::Operation> out;
    const auto add = [&](OperationNumber number, const char* caller, std::function<Json(const Json& params)> answer) {
        out.push_back(single_call({.number = number, .callers = {caller}, .at_once = kWritesAtOnce, .answer = std::move(answer), .crew = &crew}, log));
    };
    add(OperationNumber::LocalPrPromote, "concordia", [sources](const Json& params) { return promote(sources, params); });
    add(OperationNumber::LocalPrClose, "concordia", [sources](const Json& params) { return close(sources, params); });
    add(OperationNumber::LocalPrVerificationRecord, "augur",
        [sources = std::move(sources), reads](const Json& params) { return record_verification(sources, reads, params); });
    return out;
}

} // namespace revisor::wire
