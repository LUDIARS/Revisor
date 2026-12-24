// Domain: local-workspace
#include "cli/file_lock.hpp"

#include "cli/context.hpp"
#include "cli/github_access.hpp"
#include "common/node_path.hpp"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace revisor::cli {
namespace {

constexpr long long kIncompleteLockStaleMs = 120000;
constexpr std::chrono::milliseconds kPoll{25};

long long own_pid() {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<long long>(::getpid());
#endif
}

std::optional<Json> read_owner(const std::string& directory) {
    try {
        return parse_js_json(read_text_file(node_path::join({directory, "owner.json"})));
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

/** processIsGone: true / false, or nullopt when the pid cannot be judged. */
std::optional<bool> process_is_gone(const Json* pid_value) {
    if (pid_value == nullptr || !pid_value->is_number()) return std::nullopt;
    const double raw = pid_value->get<double>();
    if (raw != static_cast<double>(static_cast<long long>(raw)) || raw <= 0) return std::nullopt;
    const auto pid = static_cast<long long>(raw);
    if (pid == own_pid()) return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    const bool running = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return !running;
#else
    if (pid > 0x7fffffff) return true;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return false;
    return errno == ESRCH;
#endif
}

bool lock_can_be_reclaimed(const std::string& directory, long long now) {
    const std::optional<Json> owner = read_owner(directory);
    const Json* pid = owner && owner->is_object() && owner->contains("pid") ? &owner->at("pid") : nullptr;
    if (const auto gone = process_is_gone(pid)) return *gone;
    std::optional<long long> observed;
    if (owner && owner->is_object() && owner->contains("at") && owner->at("at").is_number()) {
        const double at = owner->at("at").get<double>();
        if (std::isfinite(at)) observed = static_cast<long long>(at);
    }
    if (!observed) {
        std::error_code code;
        const auto time = std::filesystem::last_write_time(lapilli::fs::from_utf8(directory), code);
        if (code) return false;
        const auto system = std::chrono::time_point_cast<std::chrono::milliseconds>(
            time - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
        observed = system.time_since_epoch().count();
    }
    return now - *observed > kIncompleteLockStaleMs;
}

void remove_directory(const std::string& directory) {
    std::error_code code;
    std::filesystem::remove_all(lapilli::fs::from_utf8(directory), code);
}

bool make_directory(const std::string& directory, bool& exists_already) {
    std::error_code code;
    exists_already = false;
    if (std::filesystem::create_directory(lapilli::fs::from_utf8(directory), code)) return true;
    if (!code) {
        exists_already = true;
        return false;
    }
    throw CliError("EACCES: permission denied, mkdir '" + directory + "'");
}

std::optional<std::string> acquire_once(const std::string& directory, const std::string& label, long long now);

void reclaim_lock(const std::string& directory, long long now) {
    const std::string reclaimer = directory + ".reclaimer";
    // tryAcquireLock(`${directory}.reclaimer`): its own lock directory is `<reclaimer>.lock`.
    const std::string reclaimer_directory = reclaimer + ".lock";
    std::optional<std::string> token = acquire_once(reclaimer_directory, "lock-reclaimer", now);
    if (!token) token = acquire_once(reclaimer_directory, "lock-reclaimer", now);
    if (!token) return;
    try {
        std::error_code code;
        if (std::filesystem::exists(lapilli::fs::from_utf8(directory), code) && lock_can_be_reclaimed(directory, now)) {
            remove_directory(directory);
        }
    } catch (...) {
        const auto owner = read_owner(reclaimer_directory);
        if (owner && owner->is_object() && owner->value("token", "") == *token) remove_directory(reclaimer_directory);
        throw;
    }
    const auto owner = read_owner(reclaimer_directory);
    if (owner && owner->is_object() && owner->value("token", "") == *token) remove_directory(reclaimer_directory);
}

std::string random_uuid() {
    std::string bytes = lapilli::crypto::random_bytes(16);
    bytes[6] = static_cast<char>((static_cast<unsigned char>(bytes[6]) & 0x0F) | 0x40);
    bytes[8] = static_cast<char>((static_cast<unsigned char>(bytes[8]) & 0x3F) | 0x80);
    const std::string hex = lapilli::crypto::to_hex(bytes);
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" + hex.substr(16, 4) + "-" + hex.substr(20);
}

std::optional<std::string> acquire_once(const std::string& directory, const std::string& label, long long now) {
    const std::string token = random_uuid();
    bool exists_already = false;
    if (!make_directory(directory, exists_already)) {
        if (!lock_can_be_reclaimed(directory, now)) return std::nullopt;
        reclaim_lock(directory, now);
        return std::nullopt;
    }
    Json owner = Json::object();
    owner["pid"] = own_pid();
    owner["token"] = token;
    owner["label"] = label;
    owner["at"] = now;
    const std::string path = node_path::join({directory, "owner.json"});
    const std::string text = lapilli::json::stringify(owner);
    bool written = false;
#ifdef _WIN32
    std::ofstream out(lapilli::fs::from_utf8(path), std::ios::binary);
    out << text;
    written = static_cast<bool>(out);
#else
    const int fd = ::open(lapilli::fs::from_utf8(path).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
        written = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        ::close(fd);
    }
#endif
    if (!written) {
        remove_directory(directory);
        throw CliError("EEXIST: file already exists, open '" + path + "'");
    }
    return token;
}

} // namespace

std::string new_random_uuid() { return random_uuid(); }

std::function<void()> try_acquire_lock(const std::string& path, const std::string& label) {
    const std::string directory = path + ".lock";
    {
        std::error_code code;
        std::filesystem::create_directories(lapilli::fs::from_utf8(node_path::dirname(directory)), code);
    }
    // The first attempt can end in clearing a dead holder; one retry takes the lock after that.
    std::optional<std::string> token = acquire_once(directory, label, now_millis());
    if (!token) token = acquire_once(directory, label, now_millis());
    if (!token) return {};
    auto released = std::make_shared<bool>(false);
    return [directory, token = *token, released] {
        if (*released) return;
        *released = true;
        const auto owner = read_owner(directory);
        if (owner && owner->is_object() && owner->contains("token") && owner->at("token") == token) remove_directory(directory);
    };
}

bool is_lock_held(const std::string& path) {
    const std::string directory = path + ".lock";
    std::error_code code;
    if (!std::filesystem::exists(lapilli::fs::from_utf8(directory), code)) return false;
    return !lock_can_be_reclaimed(directory, now_millis());
}

void with_file_lock(const std::string& path, const std::function<void()>& run, const std::string& label,
                    std::chrono::milliseconds timeout) {
    const std::string directory = path + ".lock";
    {
        std::error_code code;
        std::filesystem::create_directories(lapilli::fs::from_utf8(node_path::dirname(directory)), code);
    }
    const long long deadline = now_millis() + timeout.count();
    std::optional<std::string> token;
    while (!(token = acquire_once(directory, label, now_millis()))) {
        if (now_millis() >= deadline) {
            throw CliError("Timed out after " + std::to_string(timeout.count()) + "ms waiting for the Revisor lock at "
                           + directory + ".");
        }
        std::this_thread::sleep_for(kPoll);
    }
    const auto release = [&] {
        const auto owner = read_owner(directory);
        if (owner && owner->is_object() && owner->contains("token") && owner->at("token") == *token) remove_directory(directory);
    };
    try {
        run();
    } catch (...) {
        release();
        throw;
    }
    release();
}

} // namespace revisor::cli
