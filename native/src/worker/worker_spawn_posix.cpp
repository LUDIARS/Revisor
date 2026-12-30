// Domain: review-queue-scheduling
#include "worker/worker_spawn.hpp"

#include <cerrno>
#include <csignal>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace revisor::worker {
namespace {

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

} // namespace

SpawnedWorker spawn_detached(const WorkerSpawnRequest& request) {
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

bool open_private_log(const std::string& path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    // Worker output can carry checkout paths and tool diagnostics: keep the log private.
    const bool private_mode = ::fchmod(fd, 0600) == 0;
    ::close(fd);
    return private_mode;
}

} // namespace revisor::worker
