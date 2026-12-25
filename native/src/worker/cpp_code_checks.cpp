// Domain: review-gate
#include "worker/cpp_code_checks.hpp"

#include "common/js_date.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/numbers.hpp"
#include "lapilli/fs.hpp"
#include "worker/check_options.hpp"
#include "worker/node_tools.hpp"
#include "worker/process.hpp"
#include "worker/support.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace revisor::worker {

using namespace detail;

namespace {

Json cpp_error_result(const std::string& reason, double started_at) {
    Json row = Json::object();
    row["name"] = "C++ code checks (Anatomia)";
    row["status"] = "error";
    row["exitCode"] = 2;
    row["durationMs"] = static_cast<double>(js::now_millis()) - started_at;
    row["reason"] = reason;
    return row;
}

bool valid_code_check_report(const std::optional<Json>& report) {
    if (!report || !report->is_object()) return false;
    const Json* version = member(&*report, "version");
    if (version == nullptr || !version->is_number() || version->get<double>() != 1) return false;
    const Json* findings = member(&*report, "findings");
    if (!js::is_array(findings)) return false;
    for (const Json& finding : *findings) {
        if (!finding.is_object()) return false;
        const Json* file = member(&finding, "file");
        const Json* line = member(&finding, "line");
        const Json* rule = member(&finding, "rule");
        const Json* severity = member(&finding, "severity");
        if (!js::is_string(file) || !js::is_string(rule) || !js::is_string(severity)) return false;
        if (line == nullptr || !line->is_number()) return false;
        const double value = line->get<double>();
        if (!std::isfinite(value) || std::floor(value) != value) return false;
        const std::string level = severity->get<std::string>();
        if (level != "error" && level != "warning" && level != "info") return false;
    }
    return true;
}

bool is_written_line(const Json& written, const std::string& file, double line) {
    const Json* ranges = member(&written, file);
    if (!js::is_array(ranges)) return false;
    for (const Json& range : *ranges)
        if (line >= range[0].get<double>() && line <= range[1].get<double>()) return true;
    return false;
}

std::string describe_finding(const Json& finding) {
    const Json* message = member(&finding, "message");
    return js::to_string(member(&finding, "file")) + ":" + js::number_to_string(finding["line"].get<double>()) + ": " +
           finding["severity"].get<std::string>() + ": " + (js::nullish(message) ? std::string() : js::to_string(message)) +
           " [" + finding["rule"].get<std::string>() + "]";
}

} // namespace

Json parse_written_lines(const std::string& diff_text) {
    Json written = Json::object();
    std::optional<std::string> current;
    const auto digits = [](std::string_view text, std::size_t& at) {
        const std::size_t start = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') ++at;
        return at > start ? std::optional<std::string>(std::string(text.substr(start, at - start))) : std::nullopt;
    };
    for (const std::string& line : split_lines(diff_text)) {
        if (line.rfind("+++ b/", 0) == 0 && line.size() > 6) {
            const std::string name = line.substr(6);
            if (name.find('\r') == std::string::npos && name.find("\xE2\x80\xA8") == std::string::npos &&
                name.find("\xE2\x80\xA9") == std::string::npos) {
                current = name;
                if (!written.contains(name)) written[name] = Json::array();
                continue;
            }
        }
        // /^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@/
        if (!current || line.rfind("@@ -", 0) != 0) continue;
        std::size_t at = 4;
        if (!digits(line, at)) continue;
        if (at < line.size() && line[at] == ',') {
            std::size_t probe = at + 1;
            if (digits(line, probe)) at = probe;
        }
        if (line.compare(at, 2, " +") != 0) continue;
        at += 2;
        const auto start_text = digits(line, at);
        if (!start_text) continue;
        std::optional<std::string> count_text;
        if (at < line.size() && line[at] == ',') {
            std::size_t probe = at + 1;
            if (auto parsed = digits(line, probe)) {
                count_text = parsed;
                at = probe;
            }
        }
        if (line.compare(at, 3, " @@") != 0) continue;
        const auto start = js::parse_integer<long long>(*start_text);
        const auto count = count_text ? js::parse_integer<long long>(*count_text) : 1;
        // git writes no line number this large.
        if (!start || !count) continue;
        if (*count > 0) {
            const auto first = static_cast<double>(*start);
            written[*current].push_back(Json::array({first, first + static_cast<double>(*count) - 1}));
        }
    }
    return written;
}

bool is_cpp_source(const std::string& path) {
    const std::size_t dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string extension = lower_ascii(path.substr(dot + 1));
    static const std::set<std::string> kExtensions{"cc", "cpp", "cxx", "c++", "h", "hh", "hpp", "hxx", "h++", "inl", "ipp"};
    return kExtensions.count(extension) > 0;
}

std::vector<std::string> changed_source_paths(const std::string& root, const std::string& base) {
    if (base.empty() || base[0] == '-') throw std::runtime_error("base ref required");
    const auto git_paths = [&](const std::vector<std::string>& args) {
        lapilli::process::Spec spec;
        spec.argv = {"git"};
        spec.argv.insert(spec.argv.end(), args.begin(), args.end());
        spec.cwd = lapilli::fs::from_utf8(root);
        spec.timeout = std::chrono::milliseconds(10'000);
        spec.max_stdout = 4u << 20;
        spec.max_stderr = 4u << 20;
        const auto result = lapilli::process::run(spec);
        if (result.spawn_error)
            throw std::runtime_error("spawnSync git " + result.spawn_error->errno_name);
        if (result.timed_out) throw std::runtime_error("spawnSync git ETIMEDOUT");
        if (result.output_overflow) throw std::runtime_error("spawnSync git ENOBUFS");
        if (result.exit_code != 0) {
            // execFileSync's message: the command line, then stderr when there is any.
            std::string message = "Command failed:";
            for (const auto& part : spec.argv) message += " " + part;
            if (!result.err.empty()) message += "\n" + result.err;
            throw std::runtime_error(message);
        }
        const std::string listing = js::decode_utf8_lossy(result.out);
        std::vector<std::string> paths;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= listing.size(); ++i) {
            if (i == listing.size() || listing[i] == '\0') {
                if (i > start) paths.push_back(listing.substr(start, i - start));
                start = i + 1;
            }
        }
        return paths;
    };
    std::vector<std::string> out;
    for (const auto& list :
         {git_paths({"diff", "--relative", "--name-only", "-z", "--no-renames", "--diff-filter=d", base, "--"}),
          git_paths({"ls-files", "--others", "--exclude-standard", "-z"})})
        for (const std::string& path : list)
            if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
    return out;
}

Json run_native_dependency_check(const CheckOptions& options) {
    // Node runs this row in its own process, so its git children see the worker's environment,
    // not the one the registered tests get.
    const EnvList env = lapilli::process::current_environment();
    const std::string root = node_root();
    const std::string bridge = node_path::join({root, "native", "node-bridge", "native-deps-check.mjs"});
    std::vector<std::string> args{bridge, "--repo", options.worktree_path};
    if (!options.merge_base.empty()) {
        args.emplace_back("--base");
        args.push_back(options.merge_base);
    }
    const double started_at = static_cast<double>(js::now_millis());
    const ProcessResult result = run(node_program(), args, options.worktree_path, env, 10LL * 60'000);
    const auto answer = result.ok ? try_parse(result.stdout_text) : std::nullopt;
    if (!answer || !answer->is_object() || !answer->contains("row")) {
        started(options, "C++ dependency vulnerabilities (OSV)");
        Json row = Json::object();
        row["name"] = "C++ dependency vulnerabilities (OSV)";
        row["status"] = "error";
        row["exitCode"] = 2;
        row["durationMs"] = elapsed_since(started_at);
        row["reason"] = "the C++ dependency check could not be run";
        return row;
    }
    const Json row = (*answer)["row"];
    if (js::truthy(member(&*answer, "started"))) started(options, "C++ dependency vulnerabilities (OSV)");
    return row;
}

Json run_cpp_code_checks(const CheckOptions& options) {
    const double started_at = static_cast<double>(js::now_millis());
    const EnvList env = env_of(options);
    const std::string name = "C++ code checks (Anatomia)";
    if (options.merge_base.empty()) {
        const ProcessResult listing = run("git", {"ls-files", "-z"}, options.worktree_path, env, 60'000);
        if (listing.ok) {
            bool any = false;
            std::size_t start = 0;
            const std::string& text = listing.stdout_text;
            for (std::size_t i = 0; i <= text.size() && !any; ++i) {
                if (i == text.size() || text[i] == '\0') {
                    any = is_cpp_source(text.substr(start, i - start));
                    start = i + 1;
                }
            }
            if (!any) return nullptr;
        }
        started(options, name);
        return cpp_error_result("the PR's merge base is unknown, so its changed C++ files cannot be determined", started_at);
    }
    std::vector<std::string> files;
    try {
        for (const std::string& file : changed_source_paths(options.worktree_path, options.merge_base))
            if (is_cpp_source(file)) files.push_back(file);
        std::stable_sort(files.begin(), files.end(), utf16_less);
    } catch (...) {
        started(options, name);
        return cpp_error_result("the PR's changed files could not be listed", started_at);
    }
    if (files.empty()) return nullptr;
    started(options, name);
    std::string cli_path;
    try {
        cli_path = resolve_anatomia_cli(options.anatomia_folder);
    } catch (...) {
        return cpp_error_result("Anatomia CLI could not be resolved (settings: anatomiaFolder)", started_at);
    }
    std::vector<std::string> diff_args{"diff", "-U0", "--no-color", "--no-renames", "--diff-filter=d", options.merge_base, "--"};
    diff_args.insert(diff_args.end(), files.begin(), files.end());
    const ProcessResult diff = run("git", diff_args, options.worktree_path, env, 60'000);
    if (!diff.ok) return cpp_error_result("the PR's written lines could not be read from git", started_at);
    Json written = parse_written_lines(diff.stdout_text);
    for (const std::string& file : files)
        if (!written.contains(file)) written[file] = Json::array({Json::array({1, 9007199254740991.0})});
    std::string stdin_text;
    for (std::size_t i = 0; i < files.size(); ++i) stdin_text += (i ? "\n" : "") + files[i];
    stdin_text += "\n";
    const ProcessResult result =
        run(node_program(),
            {cli_path, "code-check", "--repo", options.worktree_path, "--files-from", "-", "--json", "--fail-on", "none"},
            options.worktree_path, env, 5LL * 60'000, stdin_text);
    std::optional<Json> report;
    if (result.exit_code == std::optional<int>(0)) report = try_parse(result.stdout_text);
    if (!valid_code_check_report(report))
        return cpp_error_result("anatomia code-check did not return a version 1 report", started_at);
    std::vector<const Json*> blocking;
    std::vector<const Json*> advisories;
    std::size_t scoped = 0;
    for (const Json& finding : (*report)["findings"]) {
        if (!is_written_line(written, finding["file"].get<std::string>(), finding["line"].get<double>())) continue;
        ++scoped;
        (finding["severity"] == "error" ? blocking : advisories).push_back(&finding);
    }
    Json counts = Json::object();
    counts["error"] = blocking.size();
    counts["warning"] = 0;
    counts["info"] = 0;
    for (const Json* finding : advisories) {
        const std::string level = (*finding)["severity"].get<std::string>();
        counts[level] = counts[level].get<long long>() + 1;
    }
    const bool failed = !blocking.empty();
    Json check = Json::object();
    check["name"] = name;
    check["status"] = failed ? "failed" : "passed";
    check["exitCode"] = failed ? 1 : 0;
    check["durationMs"] = static_cast<double>(js::now_millis()) - started_at;
    Json code_checks = Json::object();
    code_checks["files"] = files.size();
    code_checks["writtenFindings"] = counts;
    code_checks["outsideWrittenLines"] = (*report)["findings"].size() - scoped;
    const Json* parse_errors = member(&*report, "parseErrors");
    code_checks["parseErrors"] = js::is_array(parse_errors) ? parse_errors->size() : 0;
    check["codeChecks"] = code_checks;
    if (failed) check["reason"] = std::to_string(blocking.size()) + " blocking C++ finding(s) on lines this PR wrote";
    if (scoped > 0) {
        std::string text;
        bool first = true;
        for (const auto* list : {&blocking, &advisories}) {
            for (const Json* finding : *list) {
                if (!first) text += "\n";
                text += describe_finding(*finding);
                first = false;
            }
        }
        check["output"] = limited_output(text, 8000);
    }
    return check;
}

} // namespace revisor::worker
