// Domain: service-bootstrap
#include "cli/config_store.hpp"

#include "common/bytes.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "common/numbers.hpp"
#include "logic/host_policy.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <openssl/evp.h>
#include <openssl/kdf.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace revisor::cli::config {
namespace {

using js::Json;

const char* const kConfigPathEnv = "REVISOR_CONFIG_PATH";
const char* const kKeyPathEnv = "REVISOR_KEY_PATH";
const char* const kMasterKeyEnv = "REVISOR_MASTER_KEY";

std::string home_directory(const Env& env) {
    const bool windows = node_process::is_windows();
    if (auto home = env.get(windows ? "USERPROFILE" : "HOME")) return *home;
    const std::string account = node_process::account_home_directory();
    if (!account.empty()) return account;
    return windows ? "C:\\" : "/";
}

std::string key_path(const std::string& config_path, const Env& env) {
    if (auto override_path = env.get(kKeyPathEnv)) return *override_path;
    return node_path::join({node_path::dirname(config_path), "revisor.config.key"});
}

using js::node_base64_decode;

std::string derive_key(std::string_view master, std::string_view salt) {
    std::string key(32, '\0');
    if (EVP_PBE_scrypt(master.data(), master.size(), js::as_bytes(salt), salt.size(), 16384,
                       8, 1, 32u * 1024u * 1024u + 65536u, js::as_writable_bytes(key), key.size())
        != 1) {
        throw CliError("scrypt failed");
    }
    return key;
}

struct CipherContext {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    ~CipherContext() { EVP_CIPHER_CTX_free(ctx); }
};

/** The JSON object of the config file (readConfig). */
struct ConfigFile {
    std::string path;
    Json value;
};

ConfigFile read_config(const Env& env) {
    ConfigFile file{resolve_config_path(env), Json()};
    if (!exists(file.path)) {
        file.value = Json::object();
        file.value["version"] = 1;
        file.value["settings"] = Json::object();
        file.value["secrets"] = Json::object();
        return file;
    }
    try {
        file.value = parse_js_json(read_text_file(file.path));
        const Json& value = file.value;
        const auto object_typed = [&](const char* key) {
            if (!value.is_object() || !value.contains(key)) return false;
            const Json& item = value.at(key);
            return item.is_object() || item.is_array() || item.is_null();
        };
        const Json* version = js::get(&value, "version");
        const bool version_one = version != nullptr && version->is_number() && version->get<double>() == 1;
        if (!js::truthy(&value) || !version_one || !object_typed("settings") || !object_typed("secrets")) {
            throw CliError("invalid schema");
        }
    } catch (const std::exception&) {
        throw CliError("Revisor config is unreadable: " + file.path);
    }
    return file;
}

/** writeFileSync(path, bytes, { mode }) (the mode applies when the file is created). */
void write_file_with_mode(const std::string& path, const std::string& bytes, bool exclusive) {
    const auto native = lapilli::fs::from_utf8(path);
#ifdef _WIN32
    int flags = _O_WRONLY | _O_CREAT | _O_BINARY | (exclusive ? _O_EXCL : _O_TRUNC);
    int fd = -1;
    const errno_t opened = _wsopen_s(&fd, native.c_str(), flags, _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (opened != 0 || fd < 0) throw std::system_error(errno, std::generic_category(), path);
    const int written = _write(fd, bytes.data(), js::narrow<unsigned>(bytes.size()));
    _close(fd);
#else
    int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (exclusive ? O_EXCL : O_TRUNC);
    const int fd = ::open(native.c_str(), flags, 0600);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), path);
    const ssize_t written = ::write(fd, bytes.data(), bytes.size());
    ::close(fd);
#endif
    if (written < 0 || static_cast<std::size_t>(written) != bytes.size()) throw CliError("short write: " + path);
}

void make_directories(const std::string& path) {
    std::error_code code;
    std::filesystem::create_directories(lapilli::fs::from_utf8(path), code);
}

void write_config(const ConfigFile& file) {
    make_directories(node_path::dirname(file.path));
    write_file_with_mode(file.path, lapilli::json::stringify(file.value, 2) + "\n", false);
}

const js::JsRegex& local_key_pattern() {
    static const js::JsRegex pattern("^[A-Za-z0-9_-]{43}$");
    return pattern;
}

std::string read_master_key(const std::string& config_path, const Env& env) {
    if (auto override_key = env.get(kMasterKeyEnv)) {
        std::string trimmed = js::trim(*override_key);
        if (!trimmed.empty()) return trimmed;
    }
    const std::string path = key_path(config_path, env);
    if (exists(path)) {
        const std::string key = js::trim(read_text_file(path));
        if (!local_key_pattern().test(key)) throw CliError("Revisor config key has an invalid format: " + path);
        return key;
    }
    throw CliError("Revisor config key is unavailable: " + path);
}

std::string read_or_create_master_key(const std::string& config_path, const Env& env) {
    try {
        return read_master_key(config_path, env);
    } catch (const CliError&) {
        if (exists(key_path(config_path, env))) throw;
    }
    const std::string path = key_path(config_path, env);
    make_directories(node_path::dirname(path));
    const std::string key = lapilli::crypto::base64url_encode(lapilli::crypto::random_bytes(32));
    try {
        write_file_with_mode(path, key + "\n", true);
        return key;
    } catch (const std::system_error& error) {
        if (error.code().value() == EEXIST) return read_or_create_master_key(config_path, env);
        throw CliError("Revisor config key could not be created: " + path);
    }
}

/** `config.secrets[name]` with JavaScript's semantics for a null / array container. */
const Json* secret(const ConfigFile& file, std::string_view name) {
    return js::get_strict(js::get(&file.value, "secrets"), name, "config.secrets");
}

Json* container(ConfigFile& file, const char* key) {
    return file.value.is_object() && file.value.contains(key) ? &file.value.at(key) : nullptr;
}

void set_property(ConfigFile& file, const char* key, const std::string& name, Json value) {
    Json* target = container(file, key);
    if (target == nullptr || target->is_null()) {
        js::throw_type_error("Cannot set properties of " + std::string(target == nullptr ? "undefined" : "null")
                             + " (setting '" + name + "')");
    }
    if (target->is_object()) (*target)[name] = std::move(value);
    // An array keeps a named property that JSON.stringify never writes.
}

void delete_property(ConfigFile& file, const char* key, const std::string& name) {
    Json* target = container(file, key);
    if (target == nullptr || target->is_null()) js::throw_type_error("Cannot convert undefined or null to object");
    if (target->is_object()) target->erase(name);
}

const js::JsRegex& private_key_pattern() {
    static const js::JsRegex pattern("^-----BEGIN (?:RSA )?PRIVATE KEY-----");
    return pattern;
}

const js::JsRegex& digits_pattern() {
    static const js::JsRegex pattern("^\\d+$");
    return pattern;
}

bool valid_app_id(const std::string& app_id) {
    if (!digits_pattern().test(app_id)) return false;
    const Json text(app_id);
    return js::to_number(&text) >= 1;
}

/** String(value ?? "").trim(). */
std::string trimmed_string(const Json* value) {
    if (js::nullish(value)) return "";
    return js::trim(js::to_string(value));
}

} // namespace

std::string resolve_config_path(const Env& env) {
    if (auto path = env.non_empty(kConfigPathEnv)) return *path;
    if (node_process::is_windows()) {
        if (auto local = env.non_empty("LOCALAPPDATA")) return node_path::join({*local, "LUDIARS", "revisor.config.json"});
    }
    return node_path::join({home_directory(env), ".config", "ludiars", "revisor.config.json"});
}

bool is_encrypted_blob(const Json* value) {
    if (value == nullptr || !value->is_object()) return false;
    const Json* version = js::get(value, "version");
    if (version == nullptr || !version->is_number() || version->get<double>() != 1) return false;
    for (const char* key : {"salt", "iv", "tag", "data"})
        if (!js::is_string(js::get(value, key))) return false;
    return true;
}

Json encrypt_string(std::string_view value, std::string_view master) {
    const std::string salt = lapilli::crypto::random_bytes(16);
    const std::string iv = lapilli::crypto::random_bytes(12);
    const std::string key = derive_key(master, salt);
    const std::string plain = lapilli::json::stringify(Json(std::string(value)));
    CipherContext cipher;
    std::string data(plain.size() + 16, '\0');
    std::string tag(16, '\0');
    int length = 0;
    int final_length = 0;
    if (cipher.ctx == nullptr || EVP_EncryptInit_ex(cipher.ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_IVLEN, js::narrow<int>(iv.size()), nullptr) != 1
        || EVP_EncryptInit_ex(cipher.ctx, nullptr, nullptr, js::as_bytes(key),
                              js::as_bytes(iv))
               != 1
        || EVP_EncryptUpdate(cipher.ctx, js::as_writable_bytes(data), &length,
                             js::as_bytes(plain), js::narrow<int>(plain.size()))
               != 1
        || EVP_EncryptFinal_ex(cipher.ctx, js::as_writable_bytes(data) + length, &final_length) != 1
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_GET_TAG, 16, tag.data()) != 1) {
        throw CliError("AES-256-GCM encryption failed");
    }
    data.resize(static_cast<std::size_t>(length + final_length));
    Json blob = Json::object();
    blob["version"] = 1;
    blob["salt"] = lapilli::crypto::base64_encode(salt);
    blob["iv"] = lapilli::crypto::base64_encode(iv);
    blob["tag"] = lapilli::crypto::base64_encode(tag);
    blob["data"] = lapilli::crypto::base64_encode(data);
    return blob;
}

std::string decrypt_string(const Json* blob, std::string_view master) {
    if (!is_encrypted_blob(blob)) js::throw_type_error("Invalid encrypted config blob.");
    const std::string salt = node_base64_decode(blob->at("salt").get<std::string>());
    const std::string iv = node_base64_decode(blob->at("iv").get<std::string>());
    const std::string tag = node_base64_decode(blob->at("tag").get<std::string>());
    const std::string data = node_base64_decode(blob->at("data").get<std::string>());
    if (iv.empty()) throw CliError("Invalid initialization vector");
    const std::size_t tag_size = tag.size();
    if (!(tag_size == 4 || tag_size == 8 || (tag_size >= 12 && tag_size <= 16))) {
        throw CliError("Invalid authentication tag length: " + std::to_string(tag_size));
    }
    const std::string key = derive_key(master, salt);
    CipherContext cipher;
    std::string plain(data.size() + 16, '\0');
    std::string tag_copy = tag;
    int length = 0;
    int final_length = 0;
    if (cipher.ctx == nullptr || EVP_DecryptInit_ex(cipher.ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_IVLEN, js::narrow<int>(iv.size()), nullptr) != 1
        || EVP_DecryptInit_ex(cipher.ctx, nullptr, nullptr, js::as_bytes(key),
                              js::as_bytes(iv))
               != 1
        || EVP_DecryptUpdate(cipher.ctx, js::as_writable_bytes(plain), &length,
                             js::as_bytes(data), js::narrow<int>(data.size()))
               != 1
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_TAG, js::narrow<int>(tag_copy.size()), tag_copy.data()) != 1
        || EVP_DecryptFinal_ex(cipher.ctx, js::as_writable_bytes(plain) + length, &final_length) != 1) {
        throw CliError("Unsupported state or unable to authenticate data");
    }
    plain.resize(static_cast<std::size_t>(length + final_length));
    const Json value = parse_js_json(js::decode_utf8_lossy(plain));
    if (!value.is_string()) js::throw_type_error("Encrypted value is not a string.");
    return value.get<std::string>();
}

std::string read_workflow_token(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* secrets = js::get(&file.value, "secrets");
    const Json* blob = js::coalesce(js::get_strict(secrets, "workflowToken", "secrets"), js::get(secrets, "originToken"));
    if (!is_encrypted_blob(blob)) throw CliError("Local workflow token is not configured.");
    try {
        const std::string value = js::trim(decrypt_string(blob, read_master_key(file.path, env)));
        if (value.empty()) throw CliError("empty token");
        return value;
    } catch (const std::exception&) {
        throw CliError("Local workflow token could not be decrypted.");
    }
}

bool has_github_app_credentials(const Env& env) {
    try {
        const ConfigFile file = read_config(env);
        const Json* blob = secret(file, "githubAppCredentials");
        const Json* legacy = secret(file, "githubAppPrivateKey");
        if (!is_encrypted_blob(blob) && !is_encrypted_blob(legacy)) return false;
        const std::string master = read_master_key(file.path, env);
        Json value;
        if (is_encrypted_blob(blob)) {
            value = parse_js_json(decrypt_string(blob, master));
        } else {
            const Json* settings = js::get(&file.value, "settings");
            const Json* app_id = js::get_strict(settings, "githubAppId", "config.settings");
            value = Json::object();
            if (app_id != nullptr) value["appId"] = *app_id;
            value["privateKey"] = decrypt_string(legacy, master);
        }
        const std::string app_id = trimmed_string(js::get(&value, "appId"));
        const std::string private_key = trimmed_string(js::get(&value, "privateKey"));
        return valid_app_id(app_id) && private_key_pattern().test(private_key);
    } catch (const std::exception&) {
        return false;
    }
}

GitHubAppCredentials read_github_app_credentials(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, "githubAppCredentials");
    const Json* legacy = secret(file, "githubAppPrivateKey");
    if (!is_encrypted_blob(blob) && !is_encrypted_blob(legacy)) throw CliError("GitHub App credentials are not configured.");
    try {
        const std::string master = read_master_key(file.path, env);
        Json value;
        if (is_encrypted_blob(blob)) {
            value = parse_js_json(decrypt_string(blob, master));
        } else {
            const Json* settings = js::get(&file.value, "settings");
            const Json* app_id = js::get_strict(settings, "githubAppId", "config.settings");
            value = Json::object();
            if (app_id != nullptr) value["appId"] = *app_id;
            value["privateKey"] = decrypt_string(legacy, master);
        }
        GitHubAppCredentials credentials{trimmed_string(js::get(&value, "appId")),
                                         trimmed_string(js::get(&value, "privateKey"))};
        if (!valid_app_id(credentials.app_id) || !private_key_pattern().test(credentials.private_key)) {
            throw CliError("invalid credentials");
        }
        return credentials;
    } catch (const std::exception&) {
        throw CliError("GitHub App credentials could not be decrypted.");
    }
}

bool has_discord_webhook_url(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, "discordWebhookUrl");
    if (blob == nullptr) return false;
    try {
        const std::string value = js::trim(decrypt_string(blob, read_master_key(file.path, env)));
        if (!is_discord_webhook_url(value)) throw CliError("invalid webhook URL");
        return true;
    } catch (const std::exception&) {
        throw CliError("Discord webhook URL could not be decrypted.");
    }
}

void write_discord_webhook_url(std::string_view url, const Env& env) {
    const std::string value = js::trim(url);
    if (!is_discord_webhook_url(value)) {
        throw CliError("Discord webhook URL must be a https://discord.com/api/webhooks/... URL.");
    }
    ConfigFile file = read_config(env);
    if (Json* secrets = container(file, "secrets"); secrets == nullptr || secrets->is_null()) {
        // The assignment target is evaluated first, the sealed value (and a new key) next.
        (void)read_or_create_master_key(file.path, env);
        set_property(file, "secrets", "discordWebhookUrl", Json());
    }
    set_property(file, "secrets", "discordWebhookUrl", encrypt_string(value, read_or_create_master_key(file.path, env)));
    write_config(file);
}

void remove_discord_webhook_url(const Env& env) {
    ConfigFile file = read_config(env);
    delete_property(file, "secrets", "discordWebhookUrl");
    write_config(file);
}

namespace {

// The secrets only the native version keeps, one sealed text each.

bool has_native_secret(const char* name, const Env& env) {
    const ConfigFile file = read_config(env);
    return !js::nullish(secret(file, name));
}

void write_native_secret(const char* name, std::string_view text, const Env& env) {
    ConfigFile file = read_config(env);
    const std::string master = read_or_create_master_key(file.path, env);
    set_property(file, "secrets", name, encrypt_string(text, master));
    write_config(file);
}

void remove_native_secret(const char* name, const Env& env) {
    ConfigFile file = read_config(env);
    delete_property(file, "secrets", name);
    write_config(file);
}

std::optional<std::string> optional_native_secret(const char* name, const char* label, const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, name);
    if (js::nullish(blob)) return std::nullopt;
    try {
        return decrypt_string(blob, read_master_key(file.path, env));
    } catch (const std::exception&) {
        throw CliError(std::string(label) + " could not be decrypted.");
    }
}

constexpr const char* kConcordiaNoticeToken = "concordiaNoticeToken";
constexpr const char* kServiceLink = "serviceLink";

} // namespace

bool has_concordia_notice_token(const Env& env) { return has_native_secret(kConcordiaNoticeToken, env); }

void write_concordia_notice_token(std::string_view token, const Env& env) {
    const std::string value = js::trim(token);
    // It travels as an HTTP header value.
    const bool printable = std::all_of(value.begin(), value.end(), [](char c) { return c > ' ' && c < '\x7f'; });
    if (value.empty() || value.size() > 512 || !printable) {
        throw CliError("Concordia notice token must be 1 to 512 printable ASCII characters without spaces.");
    }
    write_native_secret(kConcordiaNoticeToken, value, env);
}

void remove_concordia_notice_token(const Env& env) { remove_native_secret(kConcordiaNoticeToken, env); }

std::optional<std::string> optional_concordia_notice_token(const Env& env) {
    return optional_native_secret(kConcordiaNoticeToken, "Concordia notice token", env);
}

bool has_service_link(const Env& env) { return has_native_secret(kServiceLink, env); }
void write_service_link(std::string_view text, const Env& env) { write_native_secret(kServiceLink, text, env); }
void remove_service_link(const Env& env) { remove_native_secret(kServiceLink, env); }
std::optional<std::string> optional_service_link(const Env& env) {
    return optional_native_secret(kServiceLink, "Service link configuration", env);
}

void write_github_app_credentials(std::string_view raw_app_id, std::string_view raw_private_key, const Env& env) {
    const std::string app_id = js::trim(raw_app_id);
    const std::string private_key = js::trim(raw_private_key);
    if (!valid_app_id(app_id)) throw CliError("GitHub App id must be a positive integer.");
    if (!private_key_pattern().test(private_key)) throw CliError("GitHub App private key must be a PEM private key.");
    ConfigFile file = read_config(env);
    Json credentials = Json::object();
    credentials["appId"] = app_id;
    credentials["privateKey"] = private_key;
    if (Json* secrets = container(file, "secrets"); secrets == nullptr || secrets->is_null()) {
        (void)read_or_create_master_key(file.path, env);
        set_property(file, "secrets", "githubAppCredentials", Json());
    }
    set_property(file, "secrets", "githubAppCredentials",
                 encrypt_string(lapilli::json::stringify(credentials), read_or_create_master_key(file.path, env)));
    delete_property(file, "secrets", "githubAppPrivateKey");
    delete_property(file, "settings", "githubAppId");
    write_config(file);
}

void remove_github_app_credentials(const Env& env) {
    ConfigFile file = read_config(env);
    delete_property(file, "secrets", "githubAppCredentials");
    delete_property(file, "secrets", "githubAppPrivateKey");
    delete_property(file, "settings", "githubAppId");
    write_config(file);
}

void write_webhook_secret(std::string_view name, std::string_view url, const Env& env) {
    static const js::JsRegex name_pattern("^webhook\\.[A-Za-z0-9_.-]+$");
    const std::string key = js::trim(name);
    if (!name_pattern.test(key)) throw CliError("Webhook secret name must be webhook.<name>.");
    const std::string value = js::trim(url);
    if (!is_discord_webhook_url(value) && !is_slack_webhook_url(value)) {
        throw CliError("Webhook URL must be a supported Discord or Slack HTTPS webhook URL.");
    }
    ConfigFile file = read_config(env);
    if (Json* secrets = container(file, "secrets"); secrets == nullptr || secrets->is_null()) {
        (void)read_or_create_master_key(file.path, env);
        set_property(file, "secrets", key, Json());
    }
    set_property(file, "secrets", key, encrypt_string(value, read_or_create_master_key(file.path, env)));
    write_config(file);
}

std::optional<std::string> optional_discord_webhook_url(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, "discordWebhookUrl");
    if (blob == nullptr) return std::nullopt;
    try {
        const std::string value = js::trim(decrypt_string(blob, read_master_key(file.path, env)));
        if (!is_discord_webhook_url(value)) throw CliError("invalid webhook URL");
        return value;
    } catch (const std::exception&) {
        throw CliError("Discord webhook URL could not be decrypted.");
    }
}

std::optional<std::string> optional_webhook_secret(std::string_view name, const Env& env) {
    static const js::JsRegex name_pattern("^webhook\\.[A-Za-z0-9_.-]+$");
    const std::string key = js::trim(name);
    if (!name_pattern.test(key)) throw CliError("Webhook secret name must be webhook.<name>.");
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, key);
    if ((blob == nullptr || blob->is_null()) && key == "webhook.discord") blob = secret(file, "discordWebhookUrl");
    if (blob == nullptr) return std::nullopt;
    try {
        const std::string value = js::trim(decrypt_string(blob, read_master_key(file.path, env)));
        if (!is_discord_webhook_url(value) && !is_slack_webhook_url(value)) throw CliError("invalid webhook URL");
        return value;
    } catch (const std::exception&) {
        throw CliError("Webhook secret '" + key + "' could not be decrypted.");
    }
}

bool is_discord_webhook_url(std::string_view value) {
    static const js::JsRegex pattern("^https:\\/\\/(?:discord\\.com|discordapp\\.com)\\/api\\/webhooks\\/\\d+\\/[\\w-]+$");
    return pattern.test(js::trim(value));
}

bool is_slack_webhook_url(std::string_view value) {
    static const js::JsRegex pattern("^https:\\/\\/hooks\\.slack\\.com\\/services\\/[A-Za-z0-9/_-]+$");
    return pattern.test(js::trim(value));
}


namespace {

bool js_is_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::floor(number) == number;
}

bool js_is_finite(const Json* value) {
    return value != nullptr && value->is_number() && std::isfinite(value->get<double>());
}

bool is_one_of(const Json* value, std::initializer_list<const char*> options) {
    if (!js::is_string(value)) return false;
    const std::string& text = value->get_ref<const std::string&>();
    for (const char* option : options)
        if (text == option) return true;
    return false;
}

/** `value.key` on the stored settings (TypeError through null, as V8 reads it). */
const Json* setting(const Json* settings, std::string_view key) { return js::get_strict(settings, key, "value"); }

Json number_json(double value) {
    if (std::isfinite(value) && std::floor(value) == value && std::fabs(value) < 9007199254740992.0) {
        return Json(static_cast<std::int64_t>(value));
    }
    return Json(value);
}

bool security_model(std::string_view value) {
    static const js::JsRegex pattern("^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$");
    return value.empty() || pattern.test(std::string(value));
}

/** hostName(value) for any JSON value (non-strings give ""). */
std::string host_name_json(const Json* value) {
    if (!js::is_string(value)) return "";
    return logic::host_name(value->get_ref<const std::string&>());
}

Json settings_defaults() {
    Json base = Json::object();
    base["anatomiaFolder"] = "";
    base["reviewScratchRoot"] = "";
    base["mergeRepositoriesRoot"] = "";
    base["anatomiaReviewGateEnabled"] = true;
    base["anatomiaDualLayerGateMode"] = "enforced";
    base["fallbackReviewer"] = "codex-sol";
    base["oppositeModelReviewEnabled"] = true;
    base["forcedReviewModel"] = "";
    base["forcedReviewEffort"] = "medium";
    base["concordiaContextEnabled"] = true;
    base["workerCount"] = 1;
    base["fastLaneSlots"] = 0;
    base["largeReviewLineThreshold"] = 1000;
    base["multiDomainReviewThreshold"] = 3;
    base["costValidationModeEnabled"] = false;
    base["costValidationSkipReview"] = false;
    base["costValidationSkipGenius"] = false;
    base["costValidationSkipAnatomiaDomain"] = false;
    base["autoMergeEnabled"] = false;
    base["autoMergeRiskThreshold"] = 100;
    base["autoMergeRequiresRuntimeVerificationClear"] = true;
    base["planAdvisor"] = "none";
    base["augurFolder"] = "";
    base["securityScanEnabled"] = true;
    base["securityFailOnSeverity"] = "high";
    base["securityMaxCostUsd"] = 5;
    base["securityScanEffort"] = "medium";
    base["securityScanModel"] = "";
    return base;
}

bool not_false(const Json* value) { return !(value != nullptr && value->is_boolean() && !value->get<bool>()); }
bool is_true(const Json* value) { return value != nullptr && value->is_boolean() && value->get<bool>(); }

} // namespace

std::optional<std::string> normalize_forced_review_model(const Json* value) {
    if (js::is_string(value)) {
        const std::string& text = value->get_ref<const std::string&>();
        if (text.empty() || text == "opus" || text == "sol") return text;
        static const js::JsRegex legacy("^gpt-\\d+(?:\\.\\d+)*-sol$");
        if (legacy.test(text)) return std::string("sol");
    }
    return std::nullopt;
}

bool is_forced_review_effort(const Json* value) {
    return js::equals(value, "") || is_one_of(value, {"low", "medium", "high"});
}

int default_fast_lane_slots(double worker_count) { return worker_count >= 2 ? 1 : 0; }

int fast_lane_reservation(double worker_count, const Json* configured_slots) {
    if (!(std::isfinite(worker_count) && std::floor(worker_count) == worker_count) || worker_count < 1) {
        js::throw_type_error("Review worker count must be a positive integer.");
    }
    const Json fallback(default_fast_lane_slots(worker_count));
    const Json* slots = js::coalesce(configured_slots, &fallback);
    bool valid = js_is_integer(slots);
    if (valid) {
        const double count = slots->get<double>();
        valid = count >= 0 && count <= 2 && count < worker_count && (worker_count == 1 ? count == 0 : count >= 1);
    }
    if (!valid) js::throw_type_error("Fast-lane slots must be 1 or 2 and leave one standard review slot.");
    return static_cast<int>(slots->get<double>());
}

std::string resolve_tool_folder(const Json* input, const Env& env) {
    const std::string trimmed = js::is_string(input) ? js::trim(input->get_ref<const std::string&>()) : std::string();
    if (trimmed.empty()) return trimmed;
    if (node_path::is_absolute(trimmed)) return trimmed;
    return node_path::resolve({node_path::dirname(resolve_config_path(env)), trimmed});
}

Json read_settings(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* value = js::get(&file.value, "settings");
    const Json base = settings_defaults();
    const bool legacy_cost = is_true(setting(value, "costValidationModeEnabled"));
    const auto skip = [&](const char* key) {
        const Json* stored = setting(value, key);
        return stored != nullptr && stored->is_boolean() ? stored->get<bool>() : legacy_cost;
    };
    const bool skip_review = skip("costValidationSkipReview");
    const bool skip_genius = skip("costValidationSkipGenius");
    const bool skip_domain = skip("costValidationSkipAnatomiaDomain");
    const Json* stored_workers = setting(value, "workerCount");
    int worker_count = 1;
    if (js_is_integer(stored_workers) && stored_workers->get<double>() >= 1 && stored_workers->get<double>() <= 8) {
        worker_count = static_cast<int>(stored_workers->get<double>());
    }
    int fast_lane_slots = default_fast_lane_slots(worker_count);
    try {
        fast_lane_slots = fast_lane_reservation(worker_count, setting(value, "fastLaneSlots"));
    } catch (const js::ThrownError&) {
    }
    Json out = Json::object();
    const std::string anatomia = resolve_tool_folder(setting(value, "anatomiaFolder"), env);
    out["anatomiaFolder"] = anatomia.empty() ? base["anatomiaFolder"] : Json(anatomia);
    const Json* scratch = setting(value, "reviewScratchRoot");
    out["reviewScratchRoot"] = js::is_string(scratch) && node_path::is_absolute(js::trim(scratch->get_ref<const std::string&>()))
        ? Json(js::trim(scratch->get_ref<const std::string&>()))
        : base["reviewScratchRoot"];
    const Json* merge_root = setting(value, "mergeRepositoriesRoot");
    out["mergeRepositoriesRoot"] = js::is_string(merge_root) && node_path::is_absolute(js::trim(merge_root->get_ref<const std::string&>()))
        ? Json(js::trim(merge_root->get_ref<const std::string&>()))
        : base["mergeRepositoriesRoot"];
    out["anatomiaReviewGateEnabled"] = not_false(setting(value, "anatomiaReviewGateEnabled"));
    const Json* gate = setting(value, "anatomiaDualLayerGateMode");
    out["anatomiaDualLayerGateMode"] = is_one_of(gate, {"advisory", "enforced"}) ? *gate : base["anatomiaDualLayerGateMode"];
    const Json* reviewer = setting(value, "fallbackReviewer");
    out["fallbackReviewer"] = is_one_of(reviewer, {"codex-sol", "claude-opus"}) ? *reviewer : base["fallbackReviewer"];
    const Json* opposite = setting(value, "oppositeModelReviewEnabled");
    out["oppositeModelReviewEnabled"] = opposite != nullptr && opposite->is_boolean() ? *opposite : base["oppositeModelReviewEnabled"];
    const auto model = normalize_forced_review_model(setting(value, "forcedReviewModel"));
    out["forcedReviewModel"] = model ? Json(*model) : base["forcedReviewModel"];
    const Json* effort = setting(value, "forcedReviewEffort");
    out["forcedReviewEffort"] = effort == nullptr ? base["forcedReviewEffort"] : is_forced_review_effort(effort) ? *effort : Json("");
    out["concordiaContextEnabled"] = not_false(setting(value, "concordiaContextEnabled"));
    out["workerCount"] = worker_count;
    out["fastLaneSlots"] = fast_lane_slots;
    const Json* large = setting(value, "largeReviewLineThreshold");
    out["largeReviewLineThreshold"] = js_is_integer(large) && large->get<double>() >= 1 ? number_json(large->get<double>()) : base["largeReviewLineThreshold"];
    const Json* domains = setting(value, "multiDomainReviewThreshold");
    out["multiDomainReviewThreshold"] = js_is_integer(domains) && domains->get<double>() >= 1 ? number_json(domains->get<double>()) : base["multiDomainReviewThreshold"];
    out["costValidationModeEnabled"] = skip_review || skip_genius || skip_domain;
    out["costValidationSkipReview"] = skip_review;
    out["costValidationSkipGenius"] = skip_genius;
    out["costValidationSkipAnatomiaDomain"] = skip_domain;
    out["autoMergeEnabled"] = is_true(setting(value, "autoMergeEnabled"));
    {
        const double score = js::to_number(setting(value, "autoMergeRiskThreshold"));
        out["autoMergeRiskThreshold"] = std::isfinite(score) && std::floor(score) == score && score >= 0 && score <= 100
            ? number_json(score)
            : base["autoMergeRiskThreshold"];
    }
    out["autoMergeRequiresRuntimeVerificationClear"] = not_false(setting(value, "autoMergeRequiresRuntimeVerificationClear"));
    const Json* advisor = setting(value, "planAdvisor");
    out["planAdvisor"] = is_one_of(advisor, {"none", "augur", "reviewer"}) ? *advisor : base["planAdvisor"];
    const std::string augur = resolve_tool_folder(setting(value, "augurFolder"), env);
    out["augurFolder"] = augur.empty() ? base["augurFolder"] : Json(augur);
    out["securityScanEnabled"] = not_false(setting(value, "securityScanEnabled"));
    const Json* severity = setting(value, "securityFailOnSeverity");
    out["securityFailOnSeverity"] = is_one_of(severity, {"critical", "high", "medium", "low"}) ? *severity : base["securityFailOnSeverity"];
    const Json* cost = setting(value, "securityMaxCostUsd");
    out["securityMaxCostUsd"] = js_is_finite(cost) && cost->get<double>() > 0 ? *cost : base["securityMaxCostUsd"];
    const Json* scan_effort = setting(value, "securityScanEffort");
    out["securityScanEffort"] = is_one_of(scan_effort, {"minimal", "low", "medium", "high", "xhigh"}) ? *scan_effort : base["securityScanEffort"];
    const Json* scan_model = setting(value, "securityScanModel");
    out["securityScanModel"] = js::is_string(scan_model) && security_model(js::trim(scan_model->get_ref<const std::string&>()))
        ? Json(js::trim(scan_model->get_ref<const std::string&>()))
        : base["securityScanModel"];
    return out;
}

Json write_settings(const Json* settings, const Env& env) {
    const Json* folder_input = js::get(settings, "anatomiaFolder");
    const std::string anatomia_input = js::is_string(folder_input) ? js::trim(folder_input->get_ref<const std::string&>()) : "";
    if (anatomia_input.empty()) throw CliError("Anatomia folder is required.");
    const Json anatomia_text(anatomia_input);
    const std::string anatomia_folder = resolve_tool_folder(&anatomia_text, env);
    const Json* reviewer = js::get(settings, "fallbackReviewer");
    if (!is_one_of(reviewer, {"codex-sol", "claude-opus"})) throw CliError("Fallback reviewer is invalid.");
    const double worker_count = js::to_number(js::get(settings, "workerCount"));
    if (!(std::isfinite(worker_count) && std::floor(worker_count) == worker_count) || worker_count < 1 || worker_count > 8) {
        throw CliError("Worker count must be an integer from 1 to 8.");
    }
    const Json* slots_input = js::get(settings, "fastLaneSlots");
    const Json fast_lane_slots = slots_input == nullptr ? Json(default_fast_lane_slots(worker_count))
                                                        : number_json(js::to_number(slots_input));
    try {
        fast_lane_reservation(worker_count, &fast_lane_slots);
    } catch (const js::ThrownError& error) {
        throw CliError(error.what());
    }
    const Json current = read_settings(env);
    const Json* model_input = js::get(settings, "forcedReviewModel");
    const auto forced_model = normalize_forced_review_model(model_input == nullptr ? &current["forcedReviewModel"] : model_input);
    if (!forced_model) throw CliError("Forced review model is invalid.");
    const Json* effort_input = js::get(settings, "forcedReviewEffort");
    const Json* forced_effort = effort_input == nullptr ? &current["forcedReviewEffort"] : effort_input;
    if (!is_forced_review_effort(forced_effort)) throw CliError("Forced review effort is invalid.");
    const auto skip_cost = [&](const char* key) {
        if (const Json* own = js::get(settings, key)) return is_true(own);
        if (const Json* legacy = js::get(settings, "costValidationModeEnabled")) return is_true(legacy);
        return is_true(&current[key]);
    };
    const bool skip_review = skip_cost("costValidationSkipReview");
    const bool skip_genius = skip_cost("costValidationSkipGenius");
    const bool skip_domain = skip_cost("costValidationSkipAnatomiaDomain");
    const auto number_or_current = [&](const char* key) {
        const Json* input = js::get(settings, key);
        return input == nullptr ? current[key].get<double>() : js::to_number(input);
    };
    const auto integral = [](double number) { return std::isfinite(number) && std::floor(number) == number; };
    const double large = number_or_current("largeReviewLineThreshold");
    if (!integral(large) || large < 1) throw CliError("Large review line threshold must be a positive integer.");
    const double domains = number_or_current("multiDomainReviewThreshold");
    if (!integral(domains) || domains < 1) throw CliError("Multi-domain review threshold must be a positive integer.");
    const double risk = number_or_current("autoMergeRiskThreshold");
    if (!integral(risk) || risk < 0 || risk > 100) throw CliError("Auto-merge risk threshold must be an integer from 0 to 100.");
    const Json* advisor_input = js::get(settings, "planAdvisor");
    const Json* advisor = advisor_input == nullptr ? &current["planAdvisor"] : advisor_input;
    if (!is_one_of(advisor, {"none", "augur", "reviewer"})) throw CliError("Plan advisor must be none, augur, or reviewer.");
    const Json* augur_input = js::get(settings, "augurFolder");
    std::string augur_folder;
    if (augur_input == nullptr) {
        augur_folder = current["augurFolder"].get<std::string>();
    } else {
        const Json trimmed(js::trim(js::to_string(augur_input)));
        augur_folder = resolve_tool_folder(&trimmed, env);
    }
    if (js::equals(advisor, "augur") && augur_folder.empty()) throw CliError("Augur folder is required when Augur plans the review.");
    const Json default_severity("high");
    const Json* severity = js::coalesce(js::get(settings, "securityFailOnSeverity"), &default_severity);
    if (!is_one_of(severity, {"critical", "high", "medium", "low"})) {
        throw CliError("Security severity must be one of: critical, high, medium, low.");
    }
    const Json* cost_input = js::get(settings, "securityMaxCostUsd");
    const double max_cost = cost_input == nullptr ? 5.0 : js::to_number(cost_input);
    if (!std::isfinite(max_cost) || max_cost <= 0) throw CliError("Security scan max cost must be a positive USD amount.");
    const Json* scan_effort_input = js::get(settings, "securityScanEffort");
    const Json* scan_effort = scan_effort_input == nullptr ? &current["securityScanEffort"] : scan_effort_input;
    if (!is_one_of(scan_effort, {"minimal", "low", "medium", "high", "xhigh"})) {
        throw CliError("Security scan effort must be one of: minimal, low, medium, high, xhigh.");
    }
    const Json* model_text_input = js::get(settings, "securityScanModel");
    Json scan_model = model_text_input == nullptr ? current["securityScanModel"]
                      : js::is_string(model_text_input) ? Json(js::trim(model_text_input->get_ref<const std::string&>()))
                                                        : *model_text_input;
    if (!scan_model.is_string() || !security_model(scan_model.get_ref<const std::string&>())) {
        throw CliError("Security scan model must be a bare model name (letters, digits, dot, dash, underscore).");
    }
    const Json* scratch_input = js::get(settings, "reviewScratchRoot");
    Json scratch = scratch_input == nullptr ? current["reviewScratchRoot"]
                   : js::is_string(scratch_input) ? Json(js::trim(scratch_input->get_ref<const std::string&>()))
                                                  : *scratch_input;
    if (!scratch.is_string() || (!scratch.get_ref<const std::string&>().empty() && !node_path::is_absolute(scratch.get_ref<const std::string&>()))) {
        throw CliError("Review scratch root must be an absolute path, or empty to use the OS temporary directory.");
    }
    const Json* merge_root_input = js::get(settings, "mergeRepositoriesRoot");
    Json merge_root = merge_root_input == nullptr ? current["mergeRepositoriesRoot"]
                      : js::is_string(merge_root_input) ? Json(js::trim(merge_root_input->get_ref<const std::string&>()))
                                                        : *merge_root_input;
    if (!merge_root.is_string()
        || (!merge_root.get_ref<const std::string&>().empty() && !node_path::is_absolute(merge_root.get_ref<const std::string&>()))) {
        throw CliError("Merge repositories root must be an absolute path, or empty to keep it beside the state database.");
    }
    const Json* gate_input = js::get(settings, "anatomiaDualLayerGateMode");
    const Json* gate = gate_input == nullptr ? &current["anatomiaDualLayerGateMode"] : gate_input;
    if (!is_one_of(gate, {"advisory", "enforced"})) throw CliError("Anatomia dual-layer gate mode must be one of: advisory, enforced.");

    const auto keep_or = [&](const char* key, bool fresh) {
        return js::get(settings, key) == nullptr ? current[key] : Json(fresh);
    };
    ConfigFile file = read_config(env);
    Json stored = Json::object();
    stored["anatomiaFolder"] = anatomia_folder;
    stored["reviewScratchRoot"] = scratch;
    stored["mergeRepositoriesRoot"] = merge_root;
    stored["anatomiaReviewGateEnabled"] = keep_or("anatomiaReviewGateEnabled", not_false(js::get(settings, "anatomiaReviewGateEnabled")));
    stored["anatomiaDualLayerGateMode"] = *gate;
    stored["fallbackReviewer"] = *reviewer;
    stored["oppositeModelReviewEnabled"] = keep_or("oppositeModelReviewEnabled", is_true(js::get(settings, "oppositeModelReviewEnabled")));
    stored["forcedReviewModel"] = *forced_model;
    stored["forcedReviewEffort"] = *forced_effort;
    stored["concordiaContextEnabled"] = not_false(js::get(settings, "concordiaContextEnabled"));
    stored["workerCount"] = number_json(worker_count);
    stored["fastLaneSlots"] = fast_lane_slots;
    stored["largeReviewLineThreshold"] = number_json(large);
    stored["multiDomainReviewThreshold"] = number_json(domains);
    stored["costValidationModeEnabled"] = skip_review || skip_genius || skip_domain;
    stored["costValidationSkipReview"] = skip_review;
    stored["costValidationSkipGenius"] = skip_genius;
    stored["costValidationSkipAnatomiaDomain"] = skip_domain;
    stored["autoMergeEnabled"] = keep_or("autoMergeEnabled", is_true(js::get(settings, "autoMergeEnabled")));
    stored["autoMergeRiskThreshold"] = number_json(risk);
    stored["autoMergeRequiresRuntimeVerificationClear"] = keep_or(
        "autoMergeRequiresRuntimeVerificationClear", not_false(js::get(settings, "autoMergeRequiresRuntimeVerificationClear")));
    stored["planAdvisor"] = *advisor;
    stored["augurFolder"] = augur_folder;
    stored["securityScanEnabled"] = not_false(js::get(settings, "securityScanEnabled"));
    stored["securityFailOnSeverity"] = *severity;
    stored["securityMaxCostUsd"] = number_json(max_cost);
    stored["securityScanEffort"] = *scan_effort;
    stored["securityScanModel"] = scan_model;
    file.value["settings"] = std::move(stored);
    write_config(file);
    return read_settings(env);
}

void write_workflow_token(const Json* token, const Env& env) {
    const std::string value = trimmed_string(token);
    if (value.empty()) throw CliError("Local workflow token must not be empty.");
    ConfigFile file = read_config(env);
    const std::string master = read_or_create_master_key(file.path, env);
    set_property(file, "secrets", "workflowToken", encrypt_string(value, master));
    write_config(file);
}

bool has_workflow_token(const Env& env) {
    try {
        read_workflow_token(env);
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<std::string> normalize_allowed_hosts_json(const Json* values) {
    if (!js::is_array(values)) js::throw_type_error("Allowed hosts must be an array.");
    if (values->size() > 64) js::throw_type_error("Allowed hosts must contain at most 64 entries.");
    std::vector<std::string> hosts;
    for (const Json& value : *values) {
        const std::string host = host_name_json(&value);
        if (host.empty()) {
            js::throw_type_error("Allowed host is invalid: " + (value.is_null() ? std::string() : js::to_string(&value)));
        }
        if (std::find(hosts.begin(), hosts.end(), host) == hosts.end()) hosts.push_back(host);
    }
    return hosts;
}

std::vector<std::string> read_allowed_hosts(const Env& env) {
    const ConfigFile file = read_config(env);
    const Json* blob = secret(file, "allowedHosts");
    if (blob == nullptr) return {};
    if (!is_encrypted_blob(blob)) throw CliError("Allowed hosts config is not encrypted.");
    try {
        const Json value = parse_js_json(decrypt_string(blob, read_master_key(file.path, env)));
        return normalize_allowed_hosts_json(&value);
    } catch (const std::exception&) {
        throw CliError("Allowed hosts config could not be decrypted.");
    }
}

std::vector<std::string> write_allowed_hosts(const Json* hosts, const Env& env) {
    std::vector<std::string> normalized;
    try {
        normalized = normalize_allowed_hosts_json(hosts);
    } catch (const std::exception& error) {
        throw CliError(error.what());
    }
    ConfigFile file = read_config(env);
    if (normalized.empty()) {
        delete_property(file, "secrets", "allowedHosts");
    } else {
        Json list = Json::array();
        for (const auto& host : normalized) list.push_back(host);
        const std::string master = read_or_create_master_key(file.path, env);
        set_property(file, "secrets", "allowedHosts", encrypt_string(lapilli::json::stringify(list), master));
    }
    write_config(file);
    return read_allowed_hosts(env);
}

void apply_merge_repositories_root_setting(const Json& settings) {
    const Json* value = settings.is_object() && settings.contains("mergeRepositoriesRoot")
                            ? &settings["mergeRepositoriesRoot"]
                            : nullptr;
    const std::string configured = value && value->is_string() ? js::trim(value->get<std::string>()) : std::string();
    const std::optional<std::string> explicit_value = Env::current().get(kMergeRepositoriesRootEnv);
    if (configured.empty() || (explicit_value && !js::trim(*explicit_value).empty())) return;
    set_process_env(kMergeRepositoriesRootEnv, configured);
}

} // namespace revisor::cli::config
