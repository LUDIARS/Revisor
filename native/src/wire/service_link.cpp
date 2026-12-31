// Domain: service-link
#include "wire/service_link.hpp"

#include <celeritas/node.hpp>
#include <portus/cbor.hpp>
#include <portus/service_session.hpp>
#include <portus/service_trust.hpp>
#include <portus/tls_mutual.hpp>

#include <algorithm>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <utility>

namespace revisor::wire {
namespace {

constexpr const char* kCernere = "cernere";

celeritas::Identity make_identity(const std::string& private_key) {
    try {
        return {.certificate_pem = portus::tls_self_signed(private_key), .private_key_pem = private_key};
    } catch (const std::invalid_argument&) {
        throw std::runtime_error("the service link's key is not an Ed25519 private key (PEM)");
    }
}

portus::ServiceLinkAnswer send(const celeritas::Peer& cernere, portus::ServiceLinkOperation operation,
                               const std::string& service_auth, const portus::Json& params, std::chrono::milliseconds wait) {
    portus::CborEncoded body = portus::cbor_encode(params);
    if (!body.bytes) return {.body = std::nullopt, .reason = portus::to_string(body.failure)};
    celeritas::Answer answer = cernere.call({.operation = static_cast<std::uint16_t>(operation),
                                             .contract_version = portus::kServiceLinkVersion,
                                             .service_auth = service_auth,
                                             .params = *std::move(body.bytes)},
                                            wait);
    if (answer.refused) return {.body = std::nullopt, .reason = answer.refused->message};
    return {.body = std::move(answer.body), .reason = std::move(answer.reason)};
}

} // namespace

bool belongs_here(const std::vector<std::string>& workers, const std::string& service) {
    return !cli::is_worker_name(service) || std::ranges::find(workers, service) != workers.end();
}

std::optional<celeritas::Caller> verify_local_caller(const portus::ServiceTrust& trust, const std::vector<std::string>& workers,
                                                     const celeritas::Credentials& credentials) {
    if (credentials.route != celeritas::Route::Local || !credentials.subject_auth.empty()) return std::nullopt;
    if (!trust.accepts({credentials.service_auth, credentials.connected_service, credentials.connected_key})) return std::nullopt;
    if (!belongs_here(workers, credentials.connected_service)) return std::nullopt;
    return celeritas::Caller{.service = credentials.connected_service};
}

struct ServiceLink::Impl {
    const Log log;
    const std::vector<std::string> workers;
    std::string key_sha256;
    portus::ServiceTrust trust;
    std::unique_ptr<celeritas::Node> node;
    std::unique_ptr<portus::ServiceSession> session;

    explicit Impl(ServiceLinkOptions options)
        : log([sink = std::move(options.log)](const std::string& line) { sink("Revisor service link: " + line); }),
          workers(std::move(options.config.workers)),
          trust(kOwnService, portus::ServicePeer{.service = kCernere, .keys = options.config.cernere_keys}) {
        celeritas::NodeOptions listen;
        listen.service = kOwnService;
        listen.identity = make_identity(options.config.private_key);
        key_sha256 = portus::tls_key_sha256(listen.identity.certificate_pem).value();
        listen.peer_check = [this](const celeritas::PeerKey& key) -> std::optional<std::string> {
            auto service = trust.service_for_key(key.sha256);
            if (service && !belongs_here(workers, *service)) return std::nullopt;
            return service;
        };
        listen.verify = [this](const celeritas::Credentials& credentials) { return verify_local_caller(trust, workers, credentials); };
        listen.operations = std::move(options.operations);
        listen.local_name = std::move(options.local_name);
        listen.workers = options.workers;
        listen.log = log;
        celeritas::Node::Started started = celeritas::Node::start(std::move(listen));
        if (!started.node) {
            throw std::runtime_error("cannot start the service link: " + std::string(celeritas::to_string(started.error)) + " " + started.detail);
        }
        node = std::move(started.node);
        const celeritas::Peer cernere = node->peer({.service = kCernere,
                                                    .local_name = std::move(options.cernere_local_name),
                                                    .url = std::move(options.config.cernere_url)});
        portus::ServiceSessionOptions opening;
        opening.client_id = std::move(options.config.client_id);
        opening.client_secret = std::move(options.config.client_secret);
        opening.key_sha256 = key_sha256;
        opening.call = [cernere](portus::ServiceLinkOperation operation, const std::string& service_auth, const portus::Json& params,
                                 std::chrono::milliseconds wait) { return send(cernere, operation, service_auth, params, wait); };
        opening.changed = [this] { node->recheck_peers(); };
        opening.log = log;
        session = std::make_unique<portus::ServiceSession>(trust, std::move(opening));
        session->start();
    }
    ~Impl() { stop(); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    /** The carrier first, so that a session waiting for Cernere's answer returns at once. */
    void stop() {
        node->stop();
        session->stop();
    }
};

ServiceLink::ServiceLink(ServiceLinkOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}
ServiceLink::~ServiceLink() = default;
const std::string& ServiceLink::key_sha256() const { return impl_->key_sha256; }
void ServiceLink::stop() { impl_->stop(); }

} // namespace revisor::wire
