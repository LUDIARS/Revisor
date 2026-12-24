// Domain: review-queue-scheduling
#include "worker/worker_spawn.hpp"

#include "cli/file_lock.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "common/node_path.hpp"
#include "common/numbers.hpp"
#include "store/retention.hpp"
#include "worker/registered_checks.hpp"
#include "worker/review_worker.hpp"
#include "worker/stage_child.hpp"

#include "lapilli/fs.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace revisor::worker {

namespace stdfs = std::filesystem;

namespace {

constexpr const char* kRoleEnv = "REVISOR_DB_ROLE";
constexpr const char* kReadyFileEnv = "REVISOR_WORKER_READY_FILE";
/** WORKER_LOG_MAX_BYTES: the size at which the log is cut when it is opened again. */
constexpr double kWorkerLogMaxBytes = 8.0 * 1024 * 1024;

bool same_env_name(const std::string& left, const std::string& right) {
#ifdef _WIN32
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(left[i])) != std::toupper(static_cast<unsigned char>(right[i])))
            return false;
    }
    return true;
#else
    return left == right;
#endif
}

/** Object spread: a later value replaces an earlier one of the same name. */
void put(EnvList& env, const std::string& name, const std::string& value) {
    for (auto& entry : env) {
        if (same_env_name(entry.first, name)) {
            entry.second = value;
            return;
        }
    }
    env.emplace_back(name, value);
}

double wall_millis() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

std::string path_text(const stdfs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

#ifndef _WIN32
std::string signal_name(int signal) {
    switch (signal) {
    case SIGHUP: return "SIGHUP";
    case SIGINT: return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGILL: return "SIGILL";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGSEGV: return "SIGSEGV";
    case SIGPIPE: return "SIGPIPE";
    case SIGTERM: return "SIGTERM";
    default: return std::to_string(signal);
    }
}

/** A POSIX child: watched with waitpid until it is let go, then reaped by a detached thread. */
struct PosixChild {
    pid_t pid = -1;
    std::mutex mutex;
    bool reaped = false;

    bool poll(std::string& how) {
        std::lock_guard<std::mutex> guard(mutex);
        if (reaped) return true;
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done != pid) return false;
        reaped = true;
        if (WIFSIGNALED(status)) how = signal_name(WTERMSIG(status));
        else if (WIFEXITED(status)) how = std::to_string(WEXITSTATUS(status));
        else how = "unknown";
        return true;
    }
};

SpawnedWorker spawn_posix(const WorkerSpawnRequest& request) {
    std::vector<std::string> arguments;
    arguments.push_back(request.executable);
    for (const std::string& arg : request.args) arguments.push_back(arg);
    std::vector<char*> argv;
    for (std::string& arg : arguments) argv.push_back(arg.data());
    argv.push_back(nullptr);
    std::vector<std::string> pairs;
    for (const auto& entry : request.env) pairs.push_back(entry.first + "=" + entry.second);
    std::vector<char*> envp;
    for (std::string& pair : pairs) envp.push_back(pair.data());
    envp.push_back(nullptr);

    int log_fd = -1;
    if (!request.log_path.empty()) {
        log_fd = ::open(request.log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (log_fd >= 0) ::fchmod(log_fd, 0600);
    }
    int status_pipe[2];
    if (::pipe(status_pipe) != 0) {
        if (log_fd >= 0) ::close(log_fd);
        throw std::system_error(errno, std::generic_category(), "spawn " + request.executable);
    }
    ::fcntl(status_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(status_pipe[1], F_SETFD, FD_CLOEXEC);
    const char* cwd = request.cwd.empty() ? nullptr : request.cwd.c_str();

    const pid_t pid = ::fork();
    if (pid == 0) {
        // Only async-signal-safe calls between fork and exec.
        ::setsid();
        sigset_t empty;
        sigemptyset(&empty);
        ::sigprocmask(SIG_SETMASK, &empty, nullptr);
        for (int signal : {SIGPIPE, SIGINT, SIGTERM, SIGHUP}) ::signal(signal, SIG_DFL);
        const int null_in = ::open("/dev/null", O_RDONLY);
        if (null_in >= 0) ::dup2(null_in, 0);
        const int out = log_fd >= 0 ? log_fd : ::open("/dev/null", O_WRONLY);
        if (out >= 0) {
            ::dup2(out, 1);
            ::dup2(out, 2);
        }
        if (cwd != nullptr && ::chdir(cwd) != 0) {
            const int code = errno;
            [[maybe_unused]] const auto written = ::write(status_pipe[1], &code, sizeof code);
            ::_exit(127);
        }
        ::execve(argv[0], argv.data(), envp.data());
        const int code = errno;
        [[maybe_unused]] const auto written = ::write(status_pipe[1], &code, sizeof code);
        ::_exit(127);
    }
    const int fork_error = errno;
    ::close(status_pipe[1]);
    if (log_fd >= 0) ::close(log_fd);
    if (pid < 0) {
        ::close(status_pipe[0]);
        throw std::system_error(fork_error, std::generic_category(), "spawn " + request.executable);
    }
    int exec_error = 0;
    ssize_t got = -1;
    do {
        got = ::read(status_pipe[0], &exec_error, sizeof exec_error);
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);
    if (got == static_cast<ssize_t>(sizeof exec_error)) {
        int ignored = 0;
        ::waitpid(pid, &ignored, 0);
        throw std::system_error(exec_error, std::generic_category(), "spawn " + request.executable);
    }

    auto child = std::make_shared<PosixChild>();
    child->pid = pid;
    SpawnedWorker spawned;
    spawned.pid = pid;
    spawned.exited = [child](std::string& how) { return child->poll(how); };
    spawned.kill = [child] {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (!child->reaped) ::kill(child->pid, SIGTERM);
    };
    spawned.release = [child] {
        // Node's libuv reaps every child; without this the ended worker stays a zombie.
        std::thread([child] {
            std::lock_guard<std::mutex> guard(child->mutex);
            if (child->reaped) return;
            int status = 0;
            while (::waitpid(child->pid, &status, 0) < 0 && errno == EINTR) {
            }
            child->reaped = true;
        }).detach();
    };
    return spawned;
}
#else
std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), js::narrow<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), js::narrow<int>(text.size()), out.data(), size);
    return out;
}

/** One argument quoted the way CommandLineToArgvW reads it back. */
void append_quoted(std::wstring& line, const std::wstring& arg) {
    if (!line.empty()) line += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') line.append(backslashes * 2 + 1, L'\\');
        else line.append(backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

struct WindowsChild {
    HANDLE process = nullptr;
    std::mutex mutex;
    ~WindowsChild() {
        if (process != nullptr) CloseHandle(process);
    }
};

SpawnedWorker spawn_windows(const WorkerSpawnRequest& request) {
    std::wstring command;
    append_quoted(command, widen(request.executable));
    for (const std::string& arg : request.args) append_quoted(command, widen(arg));

    std::vector<std::pair<std::wstring, std::wstring>> entries;
    for (const auto& entry : request.env) entries.emplace_back(widen(entry.first), widen(entry.second));
    std::sort(entries.begin(), entries.end(), [](const auto& left, const auto& right) {
        return _wcsicmp(left.first.c_str(), right.first.c_str()) < 0;
    });
    std::wstring block;
    for (const auto& entry : entries) {
        block += entry.first + L"=" + entry.second;
        block += L'\0';
    }
    block += L'\0';
    if (entries.empty()) block += L'\0';

    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE null_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE out = INVALID_HANDLE_VALUE;
    if (!request.log_path.empty()) {
        out = CreateFileW(widen(request.log_path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (out == INVALID_HANDLE_VALUE) {
        out = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    struct Handles {
        HANDLE in;
        HANDLE out;
        ~Handles() {
            if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
            if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        }
    } handles{null_in, out};

    // Pass on only the two standard handles, not every inheritable handle of the server.
    std::vector<HANDLE> inherited;
    if (null_in != INVALID_HANDLE_VALUE) inherited.push_back(null_in);
    if (out != INVALID_HANDLE_VALUE) inherited.push_back(out);
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<unsigned char> attribute_buffer(attribute_size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_buffer.data()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): 大きさを Win32 に聞いて確保した領域を渡す (§C2.5)
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    struct AttributeList {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttributeList() { DeleteProcThreadAttributeList(list); }
    } attribute_guard{attributes};
    if (!inherited.empty()
        && !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                      inherited.size() * sizeof(HANDLE), nullptr, nullptr)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.StartupInfo.hStdInput = null_in;
    startup.StartupInfo.hStdOutput = out;
    startup.StartupInfo.hStdError = out;
    startup.lpAttributeList = attributes;

    PROCESS_INFORMATION info{};
    const std::wstring cwd = widen(request.cwd);
    const DWORD flags =
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, block.data(),
                        cwd.empty() ? nullptr : cwd.c_str(), &startup.StartupInfo, &info)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "spawn " + request.executable);
    }
    CloseHandle(info.hThread);
    auto child = std::make_shared<WindowsChild>();
    child->process = info.hProcess;
    SpawnedWorker spawned;
    spawned.pid = static_cast<long long>(info.dwProcessId);
    spawned.exited = [child](std::string& how) {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process == nullptr || WaitForSingleObject(child->process, 0) != WAIT_OBJECT_0) return false;
        DWORD code = 0;
        GetExitCodeProcess(child->process, &code);
        how = std::to_string(code);
        return true;
    };
    spawned.kill = [child] {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process != nullptr) TerminateProcess(child->process, 1);
    };
    spawned.release = [child] {
        std::lock_guard<std::mutex> guard(child->mutex);
        if (child->process != nullptr) CloseHandle(child->process);
        child->process = nullptr;
    };
    return spawned;
}
#endif

stdfs::path new_ready_path(const std::string& directory) {
    const stdfs::path base = directory.empty() ? stdfs::temp_directory_path() : lapilli::fs::from_utf8(directory);
    return base / ("revisor-worker-ready-" + cli::new_random_uuid());
}

} // namespace

EnvList worker_spawn_environment(const EnvList& env) {
    EnvList out = without_db_credentials(env);
    for (const auto& entry : worker_credential_environment(env)) put(out, entry.first, entry.second);
    put(out, kRoleEnv, "worker");
    return out;
}

SpawnedWorker spawn_detached(const WorkerSpawnRequest& request) {
#ifdef _WIN32
    return spawn_windows(request);
#else
    return spawn_posix(request);
#endif
}

std::optional<std::string> prepare_worker_log(const std::string& jobs_path, double now_ms) {
    const std::string path = worker_log_path(jobs_path);
    try {
        store::rotate_worker_log(path, now_ms, 14, kWorkerLogMaxBytes);
#ifdef _WIN32
        std::ofstream probe(lapilli::fs::from_utf8(path), std::ios::binary | std::ios::app);
        if (!probe) return std::nullopt;
#else
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0) return std::nullopt;
        // Worker output can carry checkout paths and tool diagnostics: keep the log private.
        const bool private_mode = ::fchmod(fd, 0600) == 0;
        ::close(fd);
        if (!private_mode) return std::nullopt;
#endif
        return path;
    } catch (...) {
        return std::nullopt;
    }
}

EnsureWorkerResult ensure_review_worker(const EnsureWorkerOptions& options) {
    EnsureWorkerResult result;
    // The started worker holds presence itself for its lifetime; taking it here would keep the
    // child from taking its own. Two starts in a race are harmless: claims are exclusive.
    if (cli::is_lock_held(worker_presence_path(options.jobs_path))) {
        result.reason = "a review worker is already running";
        return result;
    }
    const double now_ms = options.now ? options.now() : wall_millis();
    const std::optional<std::string> log_path = prepare_worker_log(options.jobs_path, now_ms);
    const stdfs::path ready_path = new_ready_path(options.ready_dir);
    struct ReadyCleanup {
        stdfs::path path;
        ~ReadyCleanup() {
            std::error_code ignored;
            stdfs::remove(path, ignored);
        }
    } cleanup{ready_path};

    WorkerSpawnRequest request;
    request.executable = options.executable.empty() ? current_executable_path() : options.executable;
    request.args = {"run-worker"};
    request.cwd = options.cwd;
    request.env = worker_spawn_environment(options.env);
    put(request.env, kReadyFileEnv, path_text(ready_path));
    request.log_path = log_path.value_or("");
    const WorkerSpawner spawn = options.spawn ? options.spawn : WorkerSpawner(spawn_detached);
    SpawnedWorker child = spawn(request);

    const auto deadline = std::chrono::steady_clock::now() + options.ready_timeout;
    for (;;) {
        std::error_code error;
        if (stdfs::exists(ready_path, error)) break;
        std::string how;
        if (child.exited && child.exited(how)) {
            throw std::runtime_error("The review worker exited before starting (" + (how.empty() ? "unknown" : how)
                                     + ").");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            if (child.kill) child.kill();
            if (child.release) child.release();
            throw std::runtime_error("The review worker did not report readiness in time.");
        }
        std::this_thread::sleep_for(options.ready_poll);
    }
    if (child.release) child.release();
    result.started = true;
    result.pid = child.pid;
    result.log_path = log_path;
    return result;
}

// ---- persistent-queue.mjs ----

PersistentReviewQueue::PersistentReviewQueue(PersistentQueueOptions options) : options_(std::move(options)) {
    if (options_.reporter == nullptr)
        js::throw_type_error("The persistent review queue requires a lifecycle reporter.");
    if (options_.jobs == nullptr) js::throw_type_error("The persistent review queue requires a job store.");
}

Json PersistentReviewQueue::submit(const Json& request, bool force) {
    const store::EnqueueOutcome outcome = options_.jobs->enqueue(request, force);
    // A submitter that died after enqueue and before the state recorded the job id: report the
    // queued job again to repair the state. A running job is never wound back to queued.
    if (outcome.created || js::equals(js::get(&outcome.job, "status"), "queued")) options_.reporter->queued(outcome.job);
    wake();
    return outcome.job;
}

Json PersistentReviewQueue::promote(const Json& local_pr_id) {
    Json job = options_.jobs->promote(local_pr_id);
    wake();
    return job;
}

Json PersistentReviewQueue::get(const Json& id) { return options_.jobs->get(id); }
Json PersistentReviewQueue::state() { return options_.jobs->state(); }

void PersistentReviewQueue::wake() {
    // A failed start never fails the submission: the job is recorded, and the next submission,
    // a manual run-worker or the sweep picks it up. KVS (the running worker's signal) is not ported.
    if (!options_.start_worker) return;
    try {
        options_.start_worker(options_.jobs->path());
    } catch (const std::exception& error) {
        if (options_.on_worker_error) options_.on_worker_error(error);
    } catch (...) {
        if (options_.on_worker_error) options_.on_worker_error(std::runtime_error("unknown error"));
    }
}

// ---- repository-access.mjs ----

namespace {

/** trustedSourceArgs: the command-scoped safe.directory the merge path also uses. */
std::vector<std::string> trusted_source_args(const std::string& root_path, const std::vector<std::string>& args) {
    std::string source = node_path::resolve({root_path});
    std::replace(source.begin(), source.end(), '\\', '/');
    std::vector<std::string> out;
    for (const std::string& path : {source, source + "/.git"}) {
        out.push_back("-c");
        out.push_back("safe.directory=" + path);
    }
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

} // namespace

Json inspect_repository_access(const Json& repository, const GitCall& run_git) {
    Json record = Json::object();
    const Json* name = js::get(&repository, "repository");
    const Json* root = js::get(&repository, "rootPath");
    record["repository"] = name != nullptr ? *name : Json(nullptr);
    record["rootPath"] = root != nullptr ? *root : Json(nullptr);
    if (!js::truthy(root)) {
        record["ok"] = false;
        record["reason"] = "root_path is not registered.";
        return record;
    }
    const std::string root_path = js::to_string(root);
    try {
        const std::string git_dir = run_git(root_path, trusted_source_args(root_path, {"rev-parse", "--absolute-git-dir"}));
        record["ok"] = true;
        record["gitDir"] = git_dir;
    } catch (const std::exception& error) {
        record["ok"] = false;
        record["reason"] = std::string(error.what());
    }
    return record;
}

Json inspect_registered_repositories(const Json& repositories, const GitCall& run_git) {
    Json out = Json::array();
    if (!repositories.is_array()) return out;
    for (const Json& repository : repositories) out.push_back(inspect_repository_access(repository, run_git));
    return out;
}

std::vector<Json> unreachable_repositories(const Json& results) {
    std::vector<Json> out;
    if (!results.is_array()) return out;
    for (const Json& result : results)
        if (!js::truthy(js::get(&result, "ok"))) out.push_back(result);
    return out;
}

std::string format_repository_access_failure(const Json& result) {
    const Json* reason = js::get(&result, "reason");
    std::string text = js::nullish(reason) ? std::string("unknown error") : js::to_string(reason);
    // git failures come back on several lines: fold them into one, one line per checkout.
    text = std::regex_replace(text, std::regex("\\s+"), " ");
    const auto first = text.find_first_not_of(' ');
    const auto last = text.find_last_not_of(' ');
    text = first == std::string::npos ? "" : text.substr(first, last - first + 1);
    const Json* repository = js::get(&result, "repository");
    const Json* root_path = js::get(&result, "rootPath");
    return (js::nullish(repository) ? std::string("(unregistered)") : js::to_string(repository)) + " at "
           + (js::nullish(root_path) ? std::string("(no path)") : js::to_string(root_path)) + ": " + text;
}

} // namespace revisor::worker
