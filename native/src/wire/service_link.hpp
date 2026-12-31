// Domain: service-link
// @spec サービス間の接続
// Revisor's end of the link between services (Celeritas): it listens for the services of this machine and knows them
// by what is registered at Cernere. Until the register has arrived, only Cernere can connect; from then on a request
// reaches a handler only when both the key of the connection and the credential of the request agree with it, and a worker
// of Concordia only when this machine's configuration names it. The link
// starts without Cernere and keeps trying; the HTTP server does not depend on it.
#pragma once

#include "cli/service_link_config.hpp"
#include "wire/contract.hpp"

#include <celeritas/operation.hpp>

#include <portus/service_trust.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace revisor::wire {

inline constexpr const char* kOwnService = "revisor";

/**
 * Whether the service may come in at all. Cernere signs for every organization it registers and knows no organization in
 * the credential, so a worker has to be one that the configuration of this machine names. The other services have one
 * fixed name each at Cernere, and the operations list them.
 */
bool belongs_here(const std::vector<std::string>& workers, const std::string& service);

/** Check each incoming call, including calls on a connection we opened to another service. */
std::optional<celeritas::Caller> verify_local_caller(const portus::ServiceTrust& trust, const std::vector<std::string>& workers,
                                                     const celeritas::Credentials& credentials);

struct ServiceLinkOptions {
    cli::ServiceLinkConfig config;
    std::vector<celeritas::Operation> operations;
    /** The threads of the handlers. */
    std::size_t workers = 4;
    Log log;
    /** The names on this machine, empty for `revisor` and `cernere`; tests that run side by side change them. */
    std::string local_name{};
    std::string cernere_local_name{};
};

/** Thread-safety: thread-safe. What the handlers use must outlive it. */
class ServiceLink {
public:
    /** Throws std::runtime_error when it cannot listen; the text never holds the key. */
    explicit ServiceLink(ServiceLinkOptions options);
    ~ServiceLink();
    ServiceLink(const ServiceLink&) = delete;
    ServiceLink& operator=(const ServiceLink&) = delete;

    /** The fingerprint of its own public key, to compare with the one registered at Cernere. */
    [[nodiscard]] const std::string& key_sha256() const;
    /** Takes no more requests and waits for the running handlers. May be called again. */
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace revisor::wire
