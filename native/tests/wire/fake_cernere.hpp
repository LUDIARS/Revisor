// Domain: service-link
#pragma once
// The frame of the service link tests: keys made for one run and thrown away, a fake Cernere that hands out the
// register, and the services that call. The numbers and forms are those of Cernere's spec/interface/service-link.md.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <celeritas/chain_client.hpp>
#include <celeritas/node.hpp>
#include <portus/cbor.hpp>
#include <portus/crypto.hpp>
#include <portus/json.hpp>
#include <portus/service_session.hpp>
#include <portus/tls_mutual.hpp>
#include <portus/util.hpp>

namespace revisor::test {

using portus::Json;

/** A throwaway Ed25519 key. */
class ThrowawayKey {
public:
    ThrowawayKey() : key_(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"), EVP_PKEY_free) {
        if (!key_) throw std::runtime_error("no key for the test");
    }
    std::string pem() const {
        const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
        PEM_write_bio_PrivateKey(bio.get(), key_.get(), nullptr, nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(BIO_pending(bio.get())), '\0');
        (void)BIO_read(bio.get(), out.data(), static_cast<int>(out.size()));
        return out;
    }
    celeritas::Identity identity() const { return { .certificate_pem = portus::tls_self_signed(pem()), .private_key_pem = pem() }; }
    std::string fingerprint() const { return portus::tls_key_sha256(identity().certificate_pem).value(); }
    std::string public_key() const {
        std::string out(32, '\0');
        std::size_t length = out.size();
        EVP_PKEY_get_raw_public_key(key_.get(), reinterpret_cast<unsigned char*>(out.data()), &length);
        return out;
    }
    /** PASETO v4.public. */
    std::string sign(const std::string& message) const {
        const std::string header = "v4.public.";
        const std::string signed_text = le64(4) + piece(header) + piece(message) + piece("") + piece("");
        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::string signature(64, '\0');
        std::size_t length = signature.size();
        if (EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key_.get()) != 1
            || EVP_DigestSign(context.get(), reinterpret_cast<unsigned char*>(signature.data()), &length,
                   reinterpret_cast<const unsigned char*>(signed_text.data()), signed_text.size()) != 1) {
            throw std::runtime_error("cannot sign in the test");
        }
        return header + portus::base64url_encode(message + signature);
    }

private:
    static std::string le64(std::uint64_t value) {
        std::string out;
        for (int i = 0; i < 8; ++i, value >>= 8) out.push_back(static_cast<char>(value & 0xFF));
        return out;
    }
    static std::string piece(const std::string& text) { return le64(text.size()) + text; }

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key_;
};

inline std::string unique_name(const std::string& service) {
    static const std::string run = ThrowawayKey().fingerprint().substr(0, 12);
    static std::atomic<int> count{ 0 };
    return service + "-" + run + "-" + std::to_string(++count);
}

inline std::string encoded(const Json& body) { return portus::cbor_encode(body).bytes.value(); }

/** A Cernere with revisor as its only peer. */
class FakeCernere {
public:
    const std::string local_name = unique_name("cernere");
    const std::string client_id = "revisor-client";
    const std::string client_secret = "throwaway";

    explicit FakeCernere(std::string revisor_key) : revisor_key_(std::move(revisor_key)) {
        celeritas::NodeOptions options;
        options.service = "cernere";
        options.local_name = local_name;
        options.identity = key_.identity();
        options.peer_check = [this](const celeritas::PeerKey& key) -> std::optional<std::string> {
            if (key.sha256 != revisor_key_) return std::nullopt;
            return "revisor";
        };
        options.verify = [this](const celeritas::Credentials& credentials) -> std::optional<celeritas::Caller> {
            const bool opening = credentials.operation == static_cast<std::uint16_t>(portus::ServiceLinkOperation::open_session);
            if (credentials.service_auth != (opening ? client_id + ":" + client_secret : "own-token")) return std::nullopt;
            return celeritas::Caller{ .service = credentials.connected_service };
        };
        add(options, portus::ServiceLinkOperation::open_session, [this](const Json&) {
            const std::scoped_lock lock(mutex_);
            ++sessions_;
            return Json::object({ { "session", "s1" }, { "token", "own-token" }, { "expiresInMs", 900000 }, { "register", view() } });
        });
        add(options, portus::ServiceLinkOperation::issue_service_auth, [this](const Json& params) {
            return Json::object({ { "token", token("revisor", params.at("audience").as_string(), revisor_key_) }, { "expiresInMs", 900000 } });
        });
        add(options, portus::ServiceLinkOperation::wait_register, [this](const Json& params) {
            std::unique_lock lock(mutex_);
            const bool changed = wake_.wait_for(lock, std::chrono::milliseconds(300), [&] { return params.at("revision").as_string() != std::to_string(revision_); });
            return changed ? Json::object({ { "register", view() } }) : Json::object();
        });
        auto started = celeritas::Node::start(std::move(options));
        if (!started.node) throw std::runtime_error("fake Cernere: " + started.detail);
        node_ = std::move(started.node);
    }
    ~FakeCernere() { node_->stop(); }
    FakeCernere(const FakeCernere&) = delete;
    FakeCernere& operator=(const FakeCernere&) = delete;

    std::string fingerprint() const { return key_.fingerprint(); }

    /** Registers a service that revisor is linked with, in place of an earlier one of the name. */
    void allow(const std::string& service, const std::string& key, bool inbound = true, bool outbound = false) {
        change(service, Json::object({ { "service", service }, { "keys", Json::array({ key }) }, { "generation", 1 }, { "inbound", inbound },
                            { "outbound", outbound }, { "scopes", Json::array() } }));
    }
    void revoke(const std::string& service) { change(service, std::nullopt); }

    /** The credential with which `subject` calls `audience`. */
    std::string token(const std::string& subject, const std::string& audience, const std::string& key,
                      std::int64_t issued = portus::now_ms(), int generation = 1) const {
        return signer_.sign(Json::object({ { "kind", "service" }, { "sub", subject }, { "aud", audience }, { "cnf", Json::object({ { "spki", key } }) },
            { "gen", generation }, { "iat", portus::iso_time(issued) }, { "exp", portus::iso_time(issued + 900000) } }).dump());
    }
    int sessions() const {
        const std::scoped_lock lock(mutex_);
        return sessions_;
    }

private:
    template <class Answer>
    static void add(celeritas::NodeOptions& options, portus::ServiceLinkOperation operation, Answer answer) {
        options.operations.push_back({ .number = static_cast<std::uint16_t>(operation),
            .contract_versions = { portus::kServiceLinkVersion },
            .errors = { .version_unsupported = 0x0501, .unauthenticated = 0x0502, .busy = 0x0506, .unavailable = 0x0507 },
            .handle = [answer](celeritas::Request&& request, const celeritas::Reply& reply) { reply.finish(encoded(answer(request.params))); } });
    }
    void change(const std::string& service, std::optional<Json> peer) {
        // What the real one takes for the name of a project.
        if (service.size() < 2 || service.size() > 50 || service.front() < 'a' || service.front() > 'z' ||
            service.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos) {
            throw std::runtime_error("Cernere registers no service named " + service);
        }
        const std::scoped_lock lock(mutex_);
        std::erase_if(peers_, [&](const Json& known) { return known.at("service").as_string() == service; });
        if (peer) peers_.push_back(*std::move(peer));
        ++revision_;
        wake_.notify_all();
    }
    Json view() const {
        return Json::object({ { "revision", std::to_string(revision_) },
            { "signingKeys", Json::array({ Json::object({ { "kid", "v1" }, { "publicKey", portus::base64_encode(signer_.public_key()) } }) }) }, { "peers", peers_ } });
    }

    const ThrowawayKey key_;
    const ThrowawayKey signer_;
    const std::string revisor_key_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    Json::Array peers_;
    int revision_ = 1;
    int sessions_ = 0;
    std::unique_ptr<celeritas::Node> node_;
};

/** One service that calls revisor. */
class Caller {
public:
    const std::string service;
    const ThrowawayKey key;

    Caller(std::string name, std::string revisor_key, const std::string& revisor_local_name) : service(std::move(name)) {
        celeritas::NodeOptions options;
        options.service = service;
        options.identity = key.identity();
        options.local = false;
        options.peer_check = [revisor_key = std::move(revisor_key)](const celeritas::PeerKey& peer) -> std::optional<std::string> {
            if (peer.sha256 != revisor_key) return std::nullopt;
            return "revisor";
        };
        auto started = celeritas::Node::start(std::move(options));
        if (!started.node) throw std::runtime_error("caller: " + started.detail);
        node_ = std::move(started.node);
        revisor_ = node_->peer({ .service = "revisor", .local_name = revisor_local_name });
    }
    ~Caller() { node_->stop(); }
    Caller(const Caller&) = delete;
    Caller& operator=(const Caller&) = delete;

    celeritas::Answer call(celeritas::Outgoing request) const { return revisor_->call(std::move(request), std::chrono::seconds(20)); }
    /**
     * Starts a durable chain and waits for its end: { state, data, units: { name: "status[ kind][ effect]" }, results: { key: … } }, or
     * { code } when it was refused, or { lost }. `auth` is asked for each request.
     */
    Json follow(std::uint16_t operation, Json params, const std::string& chain, const std::function<std::string()>& auth) const {
        struct State {
            std::mutex mutex;
            std::condition_variable wake;
            std::optional<Json> outcome;
        };
        const auto state = std::make_shared<State>();
        celeritas::ChainClient client(*revisor_, { .first_retry_ms = 20 });
        celeritas::ChainRequest request;
        request.operation = operation;
        request.params = std::move(params);
        request.context.chain = chain;
        request.timing.timeout_ms = 60000;
        request.durable = true;
        request.credentials = [auth](std::uint16_t) { return celeritas::ChainCredentials{ .service_auth = auth() }; };
        celeritas::ChainEvents events;
        events.ended = [state](const portus::ChainCall& call, celeritas::ChainEnd end, const std::optional<celeritas::Refused>& refused) {
            const std::scoped_lock lock(state->mutex);
            state->outcome = outcome_of(call, end, refused);
            state->wake.notify_all();
        };
        client.start(std::move(request), std::move(events));
        std::unique_lock lock(state->mutex);
        state->wake.wait_for(lock, std::chrono::seconds(40), [&] { return state->outcome.has_value(); });
        Json out = state->outcome.value_or(Json::object({ { "lost", "no end" } }));
        lock.unlock();
        client.stop();
        return out;
    }

    /** Until the register has reached revisor, it cannot connect. */
    celeritas::Answer call_once_known(const celeritas::Outgoing& request) const {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (true) {
            celeritas::Answer answer = call(request);
            if (answer.body || answer.refused || std::chrono::steady_clock::now() > until) return answer;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

private:
    static Json outcome_of(const portus::ChainCall& call, celeritas::ChainEnd end, const std::optional<celeritas::Refused>& refused) {
        if (end == celeritas::ChainEnd::Refused) return Json::object({ { "code", refused ? static_cast<int>(refused->code) : 0 } });
        if (end != celeritas::ChainEnd::Finished) return Json::object({ { "lost", std::string(celeritas::to_string(end)) } });
        Json units = Json::object();
        Json results = Json::object();
        for (const auto& [id, unit] : call.units()) {
            std::string text = portus::to_string(unit.status);
            if (unit.error) text += " " + unit.error->kind;
            if (unit.effect) text += std::string(" ") + portus::to_string(*unit.effect);
            units.set(unit.name, text);
            if (!unit.key.empty() && unit.result) results.set(unit.key, *unit.result);
        }
        Json out = Json::object({ { "state", portus::to_string(call.state()) }, { "units", std::move(units) }, { "results", std::move(results) } });
        if (call.data()) out.set("data", *call.data());
        return out;
    }

    std::unique_ptr<celeritas::Node> node_;
    std::optional<celeritas::Peer> revisor_;
};

}
