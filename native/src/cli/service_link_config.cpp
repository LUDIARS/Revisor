// Domain: service-link
#include "cli/service_link_config.hpp"

#include "cli/config_store.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace revisor::cli {
namespace {

constexpr std::size_t kMaxText = 16384;
constexpr std::size_t kMaxCernereKeys = 2;
constexpr std::size_t kMaxWorkers = 16;

[[noreturn]] void refuse(const std::string& what) { throw CliError("service-link: " + what); }

std::string text_member(const Json& value, const char* name) {
    const Json* member = js::get(&value, name);
    if (member == nullptr || !member->is_string() || js::trim(member->get<std::string>()).empty()) refuse(std::string(name) + " is required.");
    return js::trim(member->get<std::string>());
}

/** A passphrase is never asked for on the terminal. */
int no_passphrase(char*, int, int, void*) { return -1; }

bool is_ed25519(const std::string& pem) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, no_passphrase, nullptr) : nullptr, EVP_PKEY_free);
    ERR_clear_error();
    return key && EVP_PKEY_is_a(key.get(), "ED25519") == 1;
}

bool is_fingerprint(const std::string& text) {
    return text.size() == 64 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/** The names of the workers. Absent: none may connect. */
std::vector<std::string> workers_of(const Json& value) {
    const Json* names = js::get(&value, "workers");
    if (names == nullptr) return {};
    std::vector<std::string> out;
    if (names->is_array()) {
        for (const Json& name : *names) out.push_back(name.is_string() ? name.get<std::string>() : std::string());
    }
    if (!names->is_array() || out.size() > kMaxWorkers || !std::ranges::all_of(out, is_worker_name)) {
        refuse("workers must hold up to 16 names of the form concordia_worker_…");
    }
    return out;
}

} // namespace

bool is_worker_name(std::string_view service) {
    constexpr std::string_view kPrefix = "concordia_worker_";
    return service.starts_with(kPrefix) && service.size() > kPrefix.size() && service.size() <= 50
        && service.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string_view::npos;
}

ServiceLinkConfig parse_service_link_config(std::string_view text) {
    if (text.size() > kMaxText) refuse("the configuration is too long.");
    Json value;
    try {
        value = parse_js_json(text);
    } catch (const CliError&) {
        refuse("the configuration must be a JSON object."); // the parser's message quotes the text
    }
    if (!value.is_object()) refuse("the configuration must be a JSON object.");
    static constexpr const char* kMembers[] = {"privateKey", "cernereKeys", "cernereUrl", "clientId", "clientSecret", "workers"};
    for (const auto& [name, member] : value.items()) {
        if (std::ranges::find(kMembers, std::string_view(name)) == std::end(kMembers)) refuse("unknown member.");
    }
    ServiceLinkConfig out;
    out.private_key = text_member(value, "privateKey") + "\n";
    if (!is_ed25519(out.private_key)) refuse("privateKey must be an Ed25519 private key (PEM).");
    const Json* keys = js::get(&value, "cernereKeys");
    if (keys != nullptr && keys->is_array()) {
        for (const Json& key : *keys) out.cernere_keys.push_back(key.is_string() ? key.get<std::string>() : std::string());
    }
    if (out.cernere_keys.empty() || out.cernere_keys.size() > kMaxCernereKeys || !std::ranges::all_of(out.cernere_keys, is_fingerprint)) {
        refuse("cernereKeys must hold one or two SHA-256 fingerprints (64 lower-case hex digits).");
    }
    if (js::get(&value, "cernereUrl") != nullptr) {
        out.cernere_url = text_member(value, "cernereUrl");
        if (!out.cernere_url.starts_with("wss://")) refuse("cernereUrl must be a wss:// URL.");
    }
    out.client_id = text_member(value, "clientId");
    out.client_secret = text_member(value, "clientSecret");
    out.workers = workers_of(value);
    return out;
}

bool has_service_link_config(const Env& env) { return config::has_service_link(env); }

void write_service_link_config(std::string_view text, const Env& env) {
    (void)parse_service_link_config(text);
    config::write_service_link(js::trim(text), env);
}

void remove_service_link_config(const Env& env) { config::remove_service_link(env); }

std::optional<ServiceLinkConfig> read_service_link_config(const Env& env) {
    const std::optional<std::string> text = config::optional_service_link(env);
    if (!text) return std::nullopt;
    return parse_service_link_config(*text);
}

} // namespace revisor::cli
