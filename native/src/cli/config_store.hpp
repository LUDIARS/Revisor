// The encrypted local config (src/config.mjs, src/crypto.mjs) for the CLI commands: where it is,
// the master key, AES-256-GCM blobs keyed by scrypt (Node's defaults: N 16384, r 8, p 1, 32 bytes),
// and the secrets the CLI reads or writes. A blob written here decrypts in Node and the other way.
#pragma once

#include "cli/context.hpp"

#include <string>
#include <string_view>

namespace revisor::cli::config {

/** resolveConfigPath(env). */
std::string resolve_config_path(const Env& env);

/** encryptString(value, master): JSON.stringify(value) sealed with a fresh salt and IV. */
Json encrypt_string(std::string_view value, std::string_view master);
/** decryptString(blob, master). Throws CliError on any failure. */
std::string decrypt_string(const Json* blob, std::string_view master);
/** isEncryptedBlob(value). */
bool is_encrypted_blob(const Json* value);

/** readWorkflowToken(env). Throws CliError ("not configured" / "could not be decrypted") or js::ThrownError. */
std::string read_workflow_token(const Env& env);

bool has_github_app_credentials(const Env& env);
struct GitHubAppCredentials {
    std::string app_id;
    std::string private_key;
};
/** readGitHubAppCredentials(env). Throws CliError ("not configured" / "could not be decrypted"). */
GitHubAppCredentials read_github_app_credentials(const Env& env);
/** hasDiscordWebhookUrl: false when unset; throws when set but unreadable. */
bool has_discord_webhook_url(const Env& env);
void write_discord_webhook_url(std::string_view url, const Env& env);
void remove_discord_webhook_url(const Env& env);
void write_github_app_credentials(std::string_view app_id, std::string_view private_key, const Env& env);
void remove_github_app_credentials(const Env& env);
void write_webhook_secret(std::string_view name, std::string_view url, const Env& env);

/** isDiscordWebhookUrl / isSlackWebhookUrl (on the trimmed text). */
bool is_discord_webhook_url(std::string_view value);
bool is_slack_webhook_url(std::string_view value);

} // namespace revisor::cli::config
