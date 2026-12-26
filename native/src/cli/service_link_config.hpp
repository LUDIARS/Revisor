// Domain: service-link
// What Revisor needs to take part in the link between services (spec/interface/service-link.md): its own key, Cernere's
// fingerprint and its credential at Cernere. One JSON text, kept encrypted in the local config; without it the link
// stays shut.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace revisor::cli {

struct ServiceLinkConfig {
    /** Secret. Ed25519, PEM. */
    std::string private_key;
    /** The SHA-256 of Cernere's public key, lower-case hex; two while Cernere changes its key. */
    std::vector<std::string> cernere_keys;
    /** wss://…, or "" when Cernere runs on this machine. */
    std::string cernere_url;
    std::string client_id;
    /** Secret. */
    std::string client_secret;
};

/** { privateKey, cernereKeys, cernereUrl?, clientId, clientSecret }. Throws CliError, which names the member and never its value. */
ServiceLinkConfig parse_service_link_config(std::string_view text);

bool has_service_link_config(const Env& env);
/** Checks the text and seals it. Takes effect at the next `revisor serve`. */
void write_service_link_config(std::string_view text, const Env& env);
void remove_service_link_config(const Env& env);
/** nullopt when unset; throws CliError when set but unreadable. */
std::optional<ServiceLinkConfig> read_service_link_config(const Env& env);

} // namespace revisor::cli
