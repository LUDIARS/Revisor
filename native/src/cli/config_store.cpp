#include "cli/config_store.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <openssl/evp.h>
#include <openssl/kdf.h>

#include <cerrno>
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
#include <pwd.h>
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
#ifdef _WIN32
    if (auto profile = env.get("USERPROFILE")) return *profile;
    return "C:\\";
#else
    if (auto home = env.get("HOME")) return *home;
    if (const passwd* entry = getpwuid(getuid()); entry != nullptr && entry->pw_dir != nullptr) return entry->pw_dir;
    return "/";
#endif
}

std::string key_path(const std::string& config_path, const Env& env) {
    if (auto override_path = env.get(kKeyPathEnv)) return *override_path;
    return node_path::join({node_path::dirname(config_path), "revisor.config.key"});
}

/** Buffer.from(text, "base64"): characters outside both alphabets are skipped. */
std::string node_base64_decode(std::string_view text) {
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (const char c : text) {
        int value = -1;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+' || c == '-') value = 62;
        else if (c == '/' || c == '_') value = 63;
        else if (c == '=') break;
        if (value < 0) continue;
        buffer = (buffer << 6) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buffer >> bits) & 0xffu));
        }
    }
    return out;
}

std::string derive_key(std::string_view master, std::string_view salt) {
    std::string key(32, '\0');
    if (EVP_PBE_scrypt(master.data(), master.size(), reinterpret_cast<const unsigned char*>(salt.data()), salt.size(), 16384,
                       8, 1, 32u * 1024u * 1024u + 65536u, reinterpret_cast<unsigned char*>(key.data()), key.size())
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
    const int written = _write(fd, bytes.data(), static_cast<unsigned>(bytes.size()));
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
#ifdef _WIN32
    if (auto local = env.non_empty("LOCALAPPDATA")) return node_path::join({*local, "LUDIARS", "revisor.config.json"});
#endif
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
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()), nullptr) != 1
        || EVP_EncryptInit_ex(cipher.ctx, nullptr, nullptr, reinterpret_cast<const unsigned char*>(key.data()),
                              reinterpret_cast<const unsigned char*>(iv.data()))
               != 1
        || EVP_EncryptUpdate(cipher.ctx, reinterpret_cast<unsigned char*>(data.data()), &length,
                             reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size()))
               != 1
        || EVP_EncryptFinal_ex(cipher.ctx, reinterpret_cast<unsigned char*>(data.data()) + length, &final_length) != 1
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
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()), nullptr) != 1
        || EVP_DecryptInit_ex(cipher.ctx, nullptr, nullptr, reinterpret_cast<const unsigned char*>(key.data()),
                              reinterpret_cast<const unsigned char*>(iv.data()))
               != 1
        || EVP_DecryptUpdate(cipher.ctx, reinterpret_cast<unsigned char*>(plain.data()), &length,
                             reinterpret_cast<const unsigned char*>(data.data()), static_cast<int>(data.size()))
               != 1
        || EVP_CIPHER_CTX_ctrl(cipher.ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag_copy.size()), tag_copy.data()) != 1
        || EVP_DecryptFinal_ex(cipher.ctx, reinterpret_cast<unsigned char*>(plain.data()) + length, &final_length) != 1) {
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

bool is_discord_webhook_url(std::string_view value) {
    static const js::JsRegex pattern("^https:\\/\\/(?:discord\\.com|discordapp\\.com)\\/api\\/webhooks\\/\\d+\\/[\\w-]+$");
    return pattern.test(js::trim(value));
}

bool is_slack_webhook_url(std::string_view value) {
    static const js::JsRegex pattern("^https:\\/\\/hooks\\.slack\\.com\\/services\\/[A-Za-z0-9/_-]+$");
    return pattern.test(js::trim(value));
}

} // namespace revisor::cli::config
