// Domain: persistent-review-state
#include "worker/db_credentials.hpp"

#include "common/js_string.hpp"
#include "worker/process.hpp"

#include <algorithm>
#include <map>
#include <mutex>

namespace revisor::worker {

namespace {

/** String#toUpperCase for the characters that can make an environment name ASCII. */
std::string upper_name(std::string_view key) {
    std::string out;
    for (const char32_t cp : js::code_points(key)) {
        if (cp >= 'a' && cp <= 'z') out += static_cast<char>(cp - 32);
        else if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp == 0x0131) out += 'I'; // dotless i
        else if (cp == 0x017F) out += 'S'; // long s
        else if (cp == 0xFB00) out += "FF";
        else if (cp == 0xFB01) out += "FI";
        else if (cp == 0xFB02) out += "FL";
        else if (cp == 0xFB03) out += "FFI";
        else if (cp == 0xFB04) out += "FFL";
        else if (cp == 0xFB05 || cp == 0xFB06) out += "ST";
        else out += "\x80"; // anything else stays outside ASCII
    }
    return out;
}

std::mutex held_mutex;
std::map<std::string, std::string>& held() {
    static std::map<std::string, std::string> values;
    return values;
}

const char* const kProductionCredentialEnv[] = {"REVISOR_DATABASE_URL", "REVISOR_KVS_URL"};
const char* const kTestCredentialEnv[] = {"TEST_DATABASE_URL", "TEST_KVS_URL"};

std::optional<std::string> non_blank(const std::string& value) {
    return js::trim(value).empty() ? std::nullopt : std::optional<std::string>(value);
}

/** CREDENTIAL_NAME of src/db-credentials.mjs, case-insensitive. */
bool credential_name(const std::string& key) {
    std::string upper;
    for (const char c : key) upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
    if (upper == "PGPASSWORD" || upper == "PGPASSFILE") return true;
    for (const std::string_view suffix : {std::string_view("DATABASE_URL"), std::string_view("KVS_URL")}) {
        if (!upper.ends_with(suffix)) continue;
        if (upper.size() == suffix.size() || upper[upper.size() - suffix.size() - 1] == '_') return true;
    }
    return false;
}

EnvList pick(std::initializer_list<const char*> names, const EnvList& env) {
    EnvList out;
    for (const char* name : names)
        if (auto value = db_credential(name, env)) out.emplace_back(name, *value);
    return out;
}

bool omits_dev(const std::string& key, const std::string& value) {
    const std::string name = js::to_lower_case(key);
    if (name == "node_env") return js::to_lower_case(js::trim(value)) == "production";
    if (name == "npm_config_production" || name == "npm_config_only") return true;
    if (name == "npm_config_omit") {
        // String(value).split(/[\s,]+/).includes("dev")
        std::string part;
        for (const char32_t cp : js::code_points(value)) {
            if (cp == ',' || js::is_js_space(cp)) {
                if (part == "dev") return true;
                part.clear();
            } else {
                std::string utf8;
                if (cp < 0x80) utf8 += static_cast<char>(cp);
                else utf8 += "\x80";
                part += utf8;
            }
        }
        return part == "dev";
    }
    return false;
}

} // namespace

void adopt_db_credentials(EnvList& env) {
    for (const auto* list : {&kProductionCredentialEnv, &kTestCredentialEnv}) {
        for (const char* name : *list) {
            for (auto it = env.begin(); it != env.end();) {
                if (upper_name(it->first) == name) {
                    if (auto value = non_blank(it->second)) {
                        std::lock_guard lock(held_mutex);
                        held()[name] = *value;
                    }
                    it = env.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
}

void forget_db_credentials() {
    std::lock_guard lock(held_mutex);
    held().clear();
}

std::optional<std::string> db_credential(std::string_view name, const EnvList& env) {
    for (const auto& [key, value] : env)
        if (upper_name(key) == name)
            if (auto present = non_blank(value)) return present;
    std::lock_guard lock(held_mutex);
    auto found = held().find(std::string(name));
    if (found == held().end()) return std::nullopt;
    return found->second;
}

EnvList without_db_credentials(const EnvList& env) {
    EnvList out;
    for (const auto& entry : env)
        if (!credential_name(entry.first)) out.push_back(entry);
    return out;
}

EnvList test_database_environment(const EnvList& env) { return pick({"TEST_DATABASE_URL", "TEST_KVS_URL"}, env); }

EnvList worker_credential_environment(const EnvList& env) {
    return pick({"REVISOR_DATABASE_URL", "REVISOR_KVS_URL", "TEST_DATABASE_URL", "TEST_KVS_URL"}, env);
}

EnvList without_db_access(const EnvList& env) {
    EnvList out;
    for (const auto& entry : without_db_credentials(env)) {
        const std::string upper = upper_name(entry.first);
        if (upper != "REVISOR_DB_ROLE" && upper != "REVISOR_KVS") out.push_back(entry);
    }
    return out;
}

EnvList registered_test_environment(const EnvList& env) {
    EnvList out;
    for (const auto& entry : without_db_access(env)) {
        // The review host's own placement (HOST_PLACEMENT_KEYS) is not the reviewed code's business.
        if (js::to_lower_case(entry.first) == "revisor_merge_repositories_root") continue;
        if (!omits_dev(entry.first, entry.second)) out.push_back(entry);
    }
    return out;
}

EnvList spread_env(const EnvList& left, const EnvList& right) {
    EnvList out = left;
    for (const auto& [key, value] : right) {
        auto found = std::find_if(out.begin(), out.end(), [&](const auto& entry) { return entry.first == key; });
        if (found != out.end()) found->second = value;
        else out.emplace_back(key, value);
    }
    return out;
}

} // namespace revisor::worker
