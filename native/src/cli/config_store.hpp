// Domain: service-bootstrap
// The encrypted local config (src/config.mjs, src/crypto.mjs) for the CLI commands: where it is,
// the master key, AES-256-GCM blobs keyed by scrypt (Node's defaults: N 16384, r 8, p 1, 32 bytes),
// and the secrets the CLI reads or writes. A blob written here decrypts in Node and the other way.
#pragma once

#include "cli/context.hpp"

#include <optional>
#include <string>
#include <vector>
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
/**
 * The key for Concordia's POST /v1/revisor/notices (`secrets.concordiaNoticeToken`, native only). Its owner
 * writes the same value into Concordia; Revisor never makes one up.
 */
bool has_concordia_notice_token(const Env& env);
void write_concordia_notice_token(std::string_view token, const Env& env);
void remove_concordia_notice_token(const Env& env);
/** nullopt when unset; throws CliError when set but unreadable. */
std::optional<std::string> optional_concordia_notice_token(const Env& env);
/** `secrets.serviceLink` (native only): the sealed text of cli/service_link_config.hpp, which checks it. */
bool has_service_link(const Env& env);
void write_service_link(std::string_view text, const Env& env);
void remove_service_link(const Env& env);
/** nullopt when unset; throws CliError when set but unreadable. */
std::optional<std::string> optional_service_link(const Env& env);
void write_github_app_credentials(std::string_view app_id, std::string_view private_key, const Env& env);
void remove_github_app_credentials(const Env& env);
void write_webhook_secret(std::string_view name, std::string_view url, const Env& env);
/** optionalDiscordWebhookUrl(env): nullopt when unset; throws CliError when set but unreadable. */
std::optional<std::string> optional_discord_webhook_url(const Env& env);
/**
 * optionalWebhookSecret(name, env): the Discord or Slack URL stored as `webhook.<name>` (the former
 * discordWebhookUrl stands in for webhook.discord); nullopt when unset, CliError when unreadable.
 */
std::optional<std::string> optional_webhook_secret(std::string_view name, const Env& env);

/** isDiscordWebhookUrl / isSlackWebhookUrl (on the trimmed text). */
bool is_discord_webhook_url(std::string_view value);
bool is_slack_webhook_url(std::string_view value);

/** writeWorkflowToken(token, env) / hasWorkflowToken(env). */
void write_workflow_token(const Json* token, const Env& env);
bool has_workflow_token(const Env& env);

/** readAllowedHosts(env) / writeAllowedHosts(hosts, env) (encrypted in config.secrets.allowedHosts). */
std::vector<std::string> read_allowed_hosts(const Env& env);
std::vector<std::string> write_allowed_hosts(const Json* hosts, const Env& env);
/** normalizeAllowedHosts(values) on any JSON value (TypeError on a non-array or a bad entry). */
std::vector<std::string> normalize_allowed_hosts_json(const Json* values);

/** resolveToolFolder(input, env): trimmed; relative paths resolve against the config file's folder. */
std::string resolve_tool_folder(const Json* input, const Env& env);
/** readSettings(env): the stored settings with their defaults, read leniently. */
Json read_settings(const Env& env);
/** writeSettings(settings, env): validates, stores and returns readSettings(env). Throws RevisorError (CliError). */
Json write_settings(const Json* settings, const Env& env);

/** MERGE_REPOSITORIES_ROOT_ENV of src/merge-repository.mjs: the merge repositories' parent directory. */
inline constexpr const char* kMergeRepositoriesRootEnv = "REVISOR_MERGE_REPOSITORIES_ROOT";
/** applyMergeRepositoriesRootSetting(process.env, settings): copies the setting unless the variable is set. */
void apply_merge_repositories_root_setting(const Json& settings);

/** normalizeForcedReviewModel(value): "", "opus", "sol" (legacy gpt-N-sol ids give "sol"), or nullopt. */
std::optional<std::string> normalize_forced_review_model(const Json* value);
/** isForcedReviewEffort(value). */
bool is_forced_review_effort(const Json* value);
/** fastLaneReservation(workerCount, configuredSlots) (TypeError when invalid); defaultFastLaneSlots. */
int fast_lane_reservation(double worker_count, const Json* configured_slots);
int default_fast_lane_slots(double worker_count);

} // namespace revisor::cli::config
