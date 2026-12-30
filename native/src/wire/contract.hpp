// Domain: service-link
// @spec サービス間の接続
// The numbers of Revisor's contract, and the operations that answer once (spec/interface/service-link.md).
// The contract number 0x08 is provisional until AIFormat's registry has it.
#pragma once

#include "wire/crew.hpp"

#include <celeritas/chain_service.hpp>
#include <celeritas/operation.hpp>
#include <portus/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::wire {

using Log = std::function<void(const std::string& line)>;

inline constexpr std::uint16_t kContractVersion = 1;

enum class OperationNumber : std::uint16_t {
    LocalPrList = 0x0801,
    LocalPrRead = 0x0802,
    LocalPrSubmit = 0x0803,
    LocalPrReview = 0x0804,
    LocalPrMerge = 0x0805,
    ServiceVersionRead = 0x0806,
    RepositoryChangesRead = 0x0807,
    RepositoryList = 0x0808,
    LocalPrReportRead = 0x0809,
    LocalPrPromote = 0x080A,
    LocalPrClose = 0x080B,
    LocalPrVerificationRecord = 0x080C,
    StateWait = 0x080D,
};

enum class ErrorCode : std::uint16_t {
    VersionUnsupported = 0x0801,
    Unauthenticated = 0x0802,
    Forbidden = 0x0803,
    InvalidArgument = 0x0804,
    Busy = 0x0805,
    Internal = 0x0806,
    LocalPrNotFound = 0x0807,
    RepositoryNotFound = 0x0808,
    PrNotOpen = 0x0809,
    PrAlreadyMerged = 0x080A,
    StaleReview = 0x080B,
    MergeInProgress = 0x080C,
    ReviewInProgress = 0x080D,
    FastLaneUnavailable = 0x080E,
    BaseMismatch = 0x080F,
    NotQueued = 0x0810,
    ReportNotReady = 0x0811,
};

/** Refuses a request. The message holds no secret, no absolute path and no output of a child process. */
class Refused : public std::runtime_error {
public:
    Refused(ErrorCode code, bool retryable, const std::string& message)
        : std::runtime_error(message), code(code), retryable(retryable) {}
    const ErrorCode code;
    const bool retryable;
};

struct SingleCall {
    OperationNumber number;
    /** The services that may call it; any other one is Forbidden. */
    std::vector<std::string> callers;
    /** Whether a worker of Concordia may call it as well (is_worker_name). */
    bool workers = false;
    /** How many run at once; one more is Busy. */
    std::size_t at_once;
    /**
     * Reads the params (a map) and answers. Called from several threads. An exception that is not Refused becomes
     * Internal, and only the log has its text.
     */
    std::function<portus::Json(const portus::Json& params)> answer;
    /** Runs `answer` there when it may wait for other work, which would hold up the link's own threads. Outlives the operation. */
    Crew* crew = nullptr;
};

celeritas::Operation single_call(SingleCall call, Log log);

/** `concordia_worker_…`: the part of Concordia that runs beside the services of one machine. The form is that of a name in Cernere's register. */
bool is_worker_name(std::string_view service);

/** The numbers with which the transport refuses on behalf of this contract. */
celeritas::ContractErrors contract_errors();
celeritas::Refusal to_refusal(const Refused& refused);

/** Whether the ledger has the chain that `request` names. A ChainEntrance::check comes before the ledger looks. */
bool is_known(const celeritas::Request& request, const celeritas::ChainService::Advance& advance);

} // namespace revisor::wire
