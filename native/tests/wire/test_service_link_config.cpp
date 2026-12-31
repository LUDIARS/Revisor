// Domain: service-link
#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "cli/service_link_config.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

using namespace revisor;
using lapilli::Json;
namespace stdfs = std::filesystem;

namespace {

std::string throwaway_key(const char* type) {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_PKEY_Q_keygen(nullptr, nullptr, type), EVP_PKEY_free);
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
    PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(BIO_pending(bio.get())), '\0');
    (void)BIO_read(bio.get(), out.data(), static_cast<int>(out.size()));
    return out;
}

Json complete() {
    return {{"privateKey", throwaway_key("ED25519")}, {"cernereKeys", Json::array({std::string(64, 'a')})}, {"clientId", "id"}, {"clientSecret", "hush"}};
}

/** The text of the refusal, or "" when it was taken. */
std::string refusal(const Json& value) {
    try {
        (void)cli::parse_service_link_config(lapilli::json::stringify(value));
        return {};
    } catch (const cli::CliError& error) {
        return error.what();
    }
}
std::string refusal(const char* member, Json value) {
    Json changed = complete();
    changed[member] = std::move(value);
    return refusal(changed);
}

} // namespace

LAPILLI_TEST("a complete configuration is taken, and what is wrong is named without its value") {
    LAPILLI_CHECK(refusal(complete()).empty());
    LAPILLI_CHECK(refusal("cernereUrl", "wss://cernere.example/link").empty());
    LAPILLI_CHECK(refusal("cernereKeys", Json::array({std::string(64, 'a'), std::string(64, 'b')})).empty());
    for (const char* member : {"privateKey", "cernereKeys", "clientId", "clientSecret"}) {
        Json missing = complete();
        missing.erase(member);
        LAPILLI_CHECK(refusal(missing).find(member) != std::string::npos);
    }
    LAPILLI_CHECK(refusal("privateKey", "not a key").find("Ed25519") != std::string::npos);
    LAPILLI_CHECK(refusal("privateKey", "not a key").find("not a key") == std::string::npos);
    LAPILLI_CHECK(refusal("privateKey", throwaway_key("X25519")).find("Ed25519") != std::string::npos);
    LAPILLI_CHECK(!refusal("cernereKeys", Json::array({std::string(64, 'A')})).empty());
    LAPILLI_CHECK(!refusal("cernereKeys", Json::array()).empty());
    LAPILLI_CHECK(!refusal("cernereUrl", "https://cernere.example").empty());
    LAPILLI_CHECK(!refusal("extra", 1).empty());
    LAPILLI_CHECK(refusal("workers", Json::array({"concordia_worker_office", "concordia_worker_vm"})).empty());
    LAPILLI_CHECK(refusal("workers", Json::array()).empty());
    for (const Json& wrong : {Json("concordia_worker_office"), Json::array({"concordia"}), Json::array({"concordia_worker_*"}), Json::array({1}), Json(nullptr)}) {
        LAPILLI_CHECK(refusal("workers", wrong).find("workers") != std::string::npos);
    }
    Json many = Json::array();
    for (int i = 0; i < 17; ++i) many.push_back("concordia_worker_" + std::to_string(i));
    LAPILLI_CHECK(!refusal("workers", many).empty());
    LAPILLI_CHECK(!refusal(Json::array()).empty());
}

LAPILLI_TEST("the configuration is kept sealed, and removing it shuts the link") {
    const stdfs::path directory = stdfs::temp_directory_path() / ("revisor-service-link-test-" + cli::new_random_uuid());
    const std::string path = lapilli::fs::to_utf8(directory / "config.json");
    stdfs::create_directories(directory);
    const cli::Env env(lapilli::process::EnvList{{"REVISOR_CONFIG_PATH", path}});
    if (cli::config::resolve_config_path(env) != path) throw std::runtime_error("the test would write the real configuration");
    LAPILLI_CHECK(!cli::has_service_link_config(env) && !cli::read_service_link_config(env));
    const Json value = complete();
    cli::write_service_link_config(lapilli::json::stringify(value), env);
    LAPILLI_CHECK(cli::has_service_link_config(env));
    const auto read = cli::read_service_link_config(env);
    LAPILLI_CHECK(read && read->private_key == value["privateKey"].get<std::string>() && read->client_secret == "hush" && read->cernere_url.empty());
    std::ostringstream stored;
    stored << std::ifstream(directory / "config.json", std::ios::binary).rdbuf();
    LAPILLI_CHECK(stored.str().find("serviceLink") != std::string::npos && stored.str().find("hush") == std::string::npos);
    cli::remove_service_link_config(env);
    LAPILLI_CHECK(!cli::read_service_link_config(env));
    std::error_code ignored;
    stdfs::remove_all(directory, ignored);
}
