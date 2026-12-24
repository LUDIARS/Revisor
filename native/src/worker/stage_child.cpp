// Domain: review-queue-scheduling
#include "worker/stage_child.hpp"

#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "lapilli/fs.hpp"
#include "lapilli/process.hpp"
#include "worker/review_tools.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace revisor::worker {

namespace stdfs = std::filesystem;

namespace {

std::string iso_now() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1,
                  utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(ms % 1000));
    return buffer;
}

std::string path_text(const stdfs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

/** A private directory for one task's progress file (owner-only, like the worker's other state). */
stdfs::path make_private_directory() {
    const stdfs::path base = stdfs::temp_directory_path();
    for (int attempt = 0; attempt < 8; ++attempt) {
        const stdfs::path candidate = base / ("revisor-stage-" + cli::new_random_uuid());
        std::error_code error;
        if (stdfs::create_directory(candidate, error)) {
            stdfs::permissions(candidate, stdfs::perms::owner_all, stdfs::perm_options::replace, error);
            return candidate;
        }
    }
    throw std::runtime_error("Could not create a private directory for the review stage.");
}

/** Reads the complete lines written since `offset` and hands each parsed record on, in order. */
void deliver_new_lines(const stdfs::path& path, std::uintmax_t& offset, std::string& partial,
                       const ProgressCall& on_progress) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return;
    in.seekg(static_cast<std::streamoff>(offset));
    if (!in) return;
    const std::string chunk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    offset += chunk.size();
    partial += chunk;
    std::size_t start = 0;
    for (std::size_t end = partial.find('\n'); end != std::string::npos; end = partial.find('\n', start)) {
        const std::string line = partial.substr(start, end - start);
        start = end + 1;
        if (line.empty()) continue;
        Json record;
        try {
            record = Json::parse(line);
        } catch (...) {
            continue;
        }
        on_progress(record);
    }
    partial.erase(0, start);
}

/** The child's answer: the last stdout line that is a { type: result | error } object. */
std::optional<Json> parse_answer(const std::string& out) {
    std::istringstream lines(out);
    std::optional<Json> answer;
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() != '{') continue;
        try {
            Json parsed = Json::parse(line);
            const Json* type = js::get(&parsed, "type");
            if (js::equals(type, "result") || js::equals(type, "error")) answer = std::move(parsed);
        } catch (...) {
        }
    }
    return answer;
}

} // namespace

std::string current_executable_path() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(size);
    return path_text(stdfs::path(buffer));
#else
    std::error_code code;
    const stdfs::path path = stdfs::read_symlink("/proc/self/exe", code);
    if (!code) return path_text(path);
    return path_text(stdfs::path(cli::executable_directory()) / "revisor-native");
#endif
}

StageLauncher child_stage_launcher(ChildStageOptions options) {
    if (options.executable.empty()) options.executable = current_executable_path();
    return [options](const Json& request, const ProgressCall& on_progress, const std::atomic<bool>& cancel,
                     const std::string& /*slot*/) -> Json {
        const stdfs::path directory = make_private_directory();
        struct Cleanup {
            stdfs::path path;
            ~Cleanup() {
                std::error_code error;
                stdfs::remove_all(path, error);
            }
        } cleanup{directory};
        const stdfs::path progress_path = directory / "progress.jsonl";
        Json input = Json::object();
        input["request"] = request;
        input["progressPath"] = path_text(progress_path);

        lapilli::process::Spec spec;
        spec.argv = {options.executable, "review-stage"};
        if (!options.cwd.empty()) spec.cwd = lapilli::fs::from_utf8(options.cwd);
        spec.stdin_data = lapilli::json::stringify(input) + "\n";
        spec.timeout = std::chrono::milliseconds(0);
        spec.max_stdout = std::size_t{512} << 20;
        spec.max_stderr = std::size_t{4} << 20;
        spec.stderr_tail_only = true;

        // Progress records are delivered in order while the child runs, and all of them before the
        // answer (Node resolves the task only after its progress chain).
        std::atomic<bool> finished{false};
        std::uintmax_t offset = 0;
        std::string partial;
        std::exception_ptr watcher_error;
        std::thread watcher([&] {
            try {
                while (!finished.load()) {
                    deliver_new_lines(progress_path, offset, partial, on_progress);
                    std::this_thread::sleep_for(options.progress_poll);
                }
            } catch (...) {
                watcher_error = std::current_exception();
            }
        });
        lapilli::process::Result result;
        try {
            result = lapilli::process::run(spec, &cancel);
        } catch (...) {
            finished = true;
            watcher.join();
            throw;
        }
        finished = true;
        watcher.join();
        if (!watcher_error) deliver_new_lines(progress_path, offset, partial, on_progress);
        // The child's diagnostics go where Node's inherited stderr went: this worker's log.
        if (!result.err.empty()) std::cerr << result.err << std::flush;

        if (result.spawn_error) throw StageWorkerExited(result.spawn_error->errno_name);
        if (const auto answer = parse_answer(result.out)) {
            if (js::equals(js::get(&*answer, "type"), "result")) {
                const Json* value = js::get(&*answer, "result");
                return value != nullptr ? *value : Json();
            }
            const Json* message = js::get(&*answer, "error");
            const std::string text = message != nullptr && message->is_string() ? message->get<std::string>() : "";
            throw std::runtime_error(text.empty() ? "PR review worker failed." : text);
        }
        if (result.signal != 0) throw StageWorkerExited(lapilli::process::signal_name(result.signal));
        if (result.exit_code >= 0) throw StageWorkerExited(std::to_string(result.exit_code));
        throw StageWorkerExited("unknown");
    };
}

int run_review_stage_entry(std::istream& in, std::ostream& out) {
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Json answer = Json::object();
    try {
        const Json input = Json::parse(text);
        const Json* request = js::get(&input, "request");
        const Json* progress_path = js::get(&input, "progressPath");
        std::ofstream progress;
        if (progress_path != nullptr && progress_path->is_string()) {
            progress.open(lapilli::fs::from_utf8(progress_path->get<std::string>()), std::ios::binary | std::ios::app);
        }
        const ProgressCall on_progress = [&](const Json& event) {
            if (!progress.is_open()) return;
            Json record = js::spread_copy(event);
            record["at"] = iso_now();
            progress << lapilli::json::stringify(record) << "\n" << std::flush;
        };
        const EnvList env = lapilli::process::current_environment();
        const Json result = run_review_work(
            request != nullptr ? *request : Json(), default_stage_operations(),
            [&env] { return configured_forced_review_model(env); },
            [&env] { return configured_forced_review_effort(env); }, on_progress);
        answer["type"] = "result";
        answer["result"] = result;
    } catch (const std::exception& error) {
        answer = Json::object();
        answer["type"] = "error";
        answer["error"] = error.what();
    }
    out << lapilli::json::stringify(answer) << "\n" << std::flush;
    return 0;
}

} // namespace revisor::worker
