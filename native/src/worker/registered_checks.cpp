// Domain: review-gate
#include "worker/registered_checks.hpp"

#include "cli/context.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/numbers.hpp"
#include "lapilli/fs.hpp"
#include "logic/leakage.hpp"
#include "logic/review_plan.hpp"
#include "worker/process.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace revisor::worker {
namespace {

namespace stdfs = std::filesystem;

double now_ms() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

double elapsed_since(double started) { return std::max(0.0, now_ms() - started); }

std::string this_platform() {
#ifdef _WIN32
    return "win32";
#elif defined(__APPLE__)
    return "darwin";
#else
    return "linux";
#endif
}

std::string platform_of(const CheckOptions& options) { return options.platform.empty() ? this_platform() : options.platform; }

EnvList env_of(const CheckOptions& options) {
    return options.env ? *options.env : lapilli::process::current_environment();
}

void started(const CheckOptions& options, const std::string& name) {
    if (!options.on_check_started) return;
    Json event = Json::object();
    event["name"] = name;
    options.on_check_started(event);
}

void reported(const CheckOptions& options, const Json& outcome) {
    if (options.on_check_result) options.on_check_result(outcome);
}

bool file_exists(const std::string& path) {
    std::error_code error;
    return stdfs::exists(lapilli::fs::from_utf8(node_path::resolve({path})), error);
}

std::optional<std::string> read_text(const std::string& path) {
    try {
        return js::decode_utf8_lossy(lapilli::fs::read_file_or_throw(lapilli::fs::from_utf8(node_path::resolve({path})),
                                                                     std::size_t{1} << 31));
    } catch (...) {
        return std::nullopt;
    }
}

/** fs.readFileSync(path, "utf8"), throwing when the path cannot be read as a file. */
std::string read_text_or_throw(const std::string& path) {
    auto text = read_text(path);
    if (!text) throw std::runtime_error("EISDIR: illegal operation on a directory, read");
    return *text;
}

/** Lines split on /\r?\n/. */
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            std::size_t end = i;
            if (end > start && i < text.size() && text[end - 1] == '\r') --end;
            lines.push_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    return lines;
}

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

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

/** JS default sort order (UTF-16 code units) for two UTF-8 strings. */
bool utf16_less(const std::string& left, const std::string& right) {
    const auto units = [](char32_t cp) { return cp >= 0x10000 ? 0xD800 + ((cp - 0x10000) >> 10) : cp; };
    const auto a = js::code_points(left);
    const auto b = js::code_points(right);
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] == b[i]) continue;
        const char32_t ua = units(a[i]);
        const char32_t ub = units(b[i]);
        if (ua != ub) return ua < ub;
        // Both supplementary with the same high surrogate: the low surrogates order as the code points.
        return a[i] < b[i];
    }
    return a.size() < b.size();
}

Json process_json(const ProcessResult& result) {
    Json out = Json::object();
    out["ok"] = result.ok;
    out["stdout"] = result.stdout_text;
    out["stderr"] = result.stderr_text;
    out["exitCode"] = result.exit_code ? Json(*result.exit_code) : Json(nullptr);
    if (result.timed_out) out["timedOut"] = true;
    return out;
}

const Json* member(const Json* object, std::string_view key) { return js::get(object, key); }

/** text.slice(0, limit) and text.length > limit, in UTF-16 units. */
Json limited_output(const std::string& text, std::size_t limit) {
    Json output = Json::object();
    output["text"] = js::slice_units(text, limit);
    output["truncated"] = js::utf16_length(text) > limit;
    return output;
}

/** Intl.NumberFormat("ja-JP", { maximumSignificantDigits: 3 }).format(value), for finite values. */
std::string format_three_significant(double value) {
    if (!std::isfinite(value)) return value != value ? "NaN" : value > 0 ? "∞" : "-∞";
    if (value == 0) return "0";
    const bool negative = value < 0;
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof buffer, std::fabs(value), std::chars_format::scientific);
    const std::string text(buffer, result.ptr);
    const std::size_t e = text.find('e');
    std::string digits;
    for (std::size_t i = 0; i < e; ++i)
        if (text[i] != '.') digits += text[i];
    int exponent = js::parse_leading_integer<int>(std::string_view(text).substr(e + 1)).value_or(0);
    if (digits.size() > 3) {
        const bool up = digits[3] >= '5';
        digits.resize(3);
        if (up) {
            int i = 2;
            while (i >= 0 && digits[static_cast<std::size_t>(i)] == '9') digits[static_cast<std::size_t>(i--)] = '0';
            if (i < 0) {
                digits.insert(digits.begin(), '1');
                digits.pop_back();
                ++exponent;
            } else {
                ++digits[static_cast<std::size_t>(i)];
            }
        }
    }
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    // digits d0.d1d2 x 10^exponent
    std::string integer;
    std::string fraction;
    if (exponent >= 0) {
        for (int i = 0; i <= exponent; ++i)
            integer += static_cast<std::size_t>(i) < digits.size() ? digits[static_cast<std::size_t>(i)] : '0';
        if (static_cast<std::size_t>(exponent + 1) < digits.size()) fraction = digits.substr(static_cast<std::size_t>(exponent + 1));
    } else {
        integer = "0";
        fraction = std::string(static_cast<std::size_t>(-exponent - 1), '0') + digits;
    }
    std::string grouped;
    for (std::size_t i = 0; i < integer.size(); ++i) {
        if (i > 0 && (integer.size() - i) % 3 == 0) grouped += ',';
        grouped += integer[i];
    }
    return (negative ? "-" : "") + grouped + (fraction.empty() ? "" : "." + fraction);
}

std::string json_string(const Json& value) { return lapilli::json::stringify(value); }

ProcessResult run(const std::string& command, const std::vector<std::string>& args, const std::string& cwd,
                  const EnvList& env, long long timeout_ms, const std::string& stdin_data = "") {
    ProcessRequest request;
    request.command = command;
    request.args = args;
    request.cwd = cwd;
    request.env = env;
    request.stdin_data = stdin_data;
    request.timeout = std::chrono::milliseconds(timeout_ms);
    return run_process(request);
}

std::optional<Json> parse(const std::string& text) {
    try {
        return js::parse_json(text);
    } catch (...) {
        return std::nullopt;
    }
}

// ---- held credentials ----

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
        if (!ends_with(upper, suffix)) continue;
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

// ---- Augur ----

bool record_in_domain(const Json& record, const std::string& domain) {
    const Json* domains = member(&record, "domains");
    static const Json empty = Json::object();
    const Json& scope = js::nullish(domains) ? empty : *domains;
    for (const char* key : {"business", "program"}) {
        const Json* list = member(&scope, key);
        if (js::nullish(list)) continue;
        if (list->is_array()) {
            for (const Json& item : *list)
                if (item.is_string() && item.get<std::string>() == domain) return true;
        } else if (list->is_string()) {
            // Spreading a string yields its characters (code points).
            const std::string text = list->get<std::string>();
            std::size_t at = 0;
            while (at < text.size()) {
                const unsigned char lead = static_cast<unsigned char>(text[at]);
                const std::size_t width = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
                if (text.compare(at, width, domain) == 0 && domain.size() == width) return true;
                at += width;
            }
        } else {
            throw std::runtime_error("domains is not iterable");
        }
    }
    return false;
}

std::optional<std::string> bus_of(const Json& record) {
    const Json* tags = member(&record, "tags");
    if (!js::is_array(tags)) return std::nullopt;
    for (const Json& tag : *tags) {
        if (!tag.is_string()) continue;
        const std::string text = tag.get<std::string>();
        if (text.rfind("bus:", 0) != 0) continue;
        const std::string name = text.substr(4);
        if (name.empty() || name.size() > 64) continue;
        if (std::all_of(name.begin(), name.end(), [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                       c == '.' || c == '-';
            }))
            return name;
    }
    return std::nullopt;
}

bool passes_test_credentials(const Json* bus) {
    const Json* env = member(bus, "env");
    if (!js::is_array(env)) return false;
    for (const Json& name : *env)
        if (name.is_string() && (name.get<std::string>() == "TEST_DATABASE_URL" || name.get<std::string>() == "TEST_KVS_URL"))
            return true;
    return false;
}

std::string augur_block_name(const std::string& domain, const Json& unit) {
    const Json* bus = member(&unit, "bus");
    return js::nullish(bus) ? domain : domain + " / " + js::to_string(bus);
}

/** The JS default sort of record ids (strings by UTF-16 order, undefined last). */
std::string joined_sorted_ids(const std::vector<const Json*>& ids) {
    std::vector<std::string> text;
    std::size_t undefined_count = 0;
    for (const Json* id : ids) {
        if (id == nullptr) ++undefined_count;
        else text.push_back(js::to_string(id));
    }
    std::stable_sort(text.begin(), text.end(), utf16_less);
    std::string out;
    bool first = true;
    for (const std::string& item : text) {
        if (!first) out += ",";
        out += item;
        first = false;
    }
    for (std::size_t i = 0; i < undefined_count; ++i) {
        if (!first) out += ",";
        first = false;
    }
    return out;
}

Json augur_error_row(const std::string& domain, std::string reason) {
    Json row = Json::object();
    row["name"] = "動作ブロック (" + domain + ")";
    row["domain"] = domain;
    row["status"] = "error";
    row["total"] = 0;
    row["passed"] = 0;
    row["failed"] = 0;
    row["durationMs"] = 0;
    row["runId"] = nullptr;
    row["exitCode"] = nullptr;
    row["reason"] = std::move(reason);
    return row;
}

Json run_augur_domain_bundles(const CheckOptions& options, const EnvList& env, const EnvList& database_env) {
    const std::string cli_path = node_path::join({options.augur_folder, "bin", "augur.mjs"});
    const std::vector<std::string> domains = target_domain_names(options.target_domains);
    Json rows = Json::array();
    if (domains.empty()) {
        Json row = Json::object();
        row["name"] = "動作ブロック (対象ドメインなし)";
        row["domain"] = nullptr;
        row["status"] = "error";
        row["total"] = 0;
        row["passed"] = 0;
        row["failed"] = 0;
        row["durationMs"] = 0;
        row["runId"] = nullptr;
        row["exitCode"] = nullptr;
        row["reason"] = "対象ドメインを取得できないため動作ブロックを実行できませんでした";
        row["augurLedgerPresent"] = true;
        rows.push_back(std::move(row));
        return rows;
    }
    if (options.augur_folder.empty() || !file_exists(cli_path)) {
        for (const std::string& domain : domains)
            rows.push_back(augur_error_row(domain, domain + " の動作ブロックを実行できませんでした"));
        return rows;
    }
    const auto plan_for = augur_bus_planner(options.worktree_path);
    struct Unit {
        std::string domain;
        Json unit;
    };
    std::vector<Unit> units;
    for (const std::string& domain : domains)
        for (const Json& unit : plan_for(domain)) units.push_back({domain, unit});
    const std::string node = node_program();
    const EnvList database_unit_env = spread_env(env, database_env);
    std::vector<std::future<Json>> running;
    for (const Unit& unit : units) {
        running.push_back(std::async(std::launch::async, [&, unit]() {
            const double started_at = now_ms();
            std::vector<std::string> args{cli_path, "tests", "run", "--repo", options.worktree_path, "--bundle",
                                          unit.unit["bundle"].get<std::string>()};
            if (!unit.unit["bus"].is_null()) {
                args.emplace_back("--bus");
                args.push_back(unit.unit["bus"].get<std::string>());
            }
            args.emplace_back("--for-revisor");
            args.emplace_back("--json");
            const bool database = unit.unit["database"].get<bool>();
            const ProcessResult result = run(node, args, options.worktree_path, database ? database_unit_env : env,
                                             options.augur_block_timeout_ms);
            return augur_outcome(augur_block_name(unit.domain, unit.unit), process_json(result), elapsed_since(started_at),
                                 static_cast<double>(options.augur_block_timeout_ms));
        }));
    }
    Json run_ids = Json::array();
    for (auto& future : running) {
        Json outcome = future.get();
        run_ids.push_back(outcome["runId"]);
        rows.push_back(std::move(outcome));
    }
    Json experience = Json::object();
    if (options.head_sha) {
        experience = experience_evidence_for(options.worktree_path, *options.head_sha, run_ids);
    } else {
        experience["status"] = "unverified";
        experience["count"] = 0;
    }
    Json last = Json::object();
    last["name"] = "体験ブロック";
    last["status"] = "skipped";
    last["durationMs"] = 0;
    last["experience"] = experience;
    last["reason"] = experience["status"] == "recorded" ? "evidence " + js::to_string(&experience["count"]) + " 件"
                                                        : std::string("未確認");
    rows.push_back(std::move(last));
    return rows;
}

Json report_outcomes(const CheckOptions& options, const Json& outcomes) {
    for (const Json& outcome : outcomes) reported(options, outcome);
    return outcomes;
}

std::string test_cwd(const std::string& worktree_path, const std::string& configured_cwd) {
    const std::string path = node_path::resolve({worktree_path, configured_cwd});
    // path.relative(resolve(worktreePath), path), enough to see whether it starts with "..".
    const std::string root = node_path::resolve({worktree_path});
    std::string from_root;
    if (path == root) from_root = "";
    else if (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
             (path[root.size()] == node_path::separator() || root.back() == node_path::separator()))
        from_root = path.substr(root.size() + (root.back() == node_path::separator() ? 0 : 1));
    else from_root = "..";
    if (from_root.rfind("..", 0) == 0) throw std::runtime_error("Test cwd escapes the review worktree: " + configured_cwd);
    return path;
}

Json cpp_error_result(const std::string& reason, double started_at) {
    Json row = Json::object();
    row["name"] = "C++ code checks (Anatomia)";
    row["status"] = "error";
    row["exitCode"] = 2;
    row["durationMs"] = now_ms() - started_at;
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

// ---- the Node tools ----

std::string node_program() {
    auto configured = lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NODE");
    if (configured && !configured->empty()) return *configured;
    return "node";
}

std::string node_root() {
    auto configured = lapilli::process::env_get(lapilli::process::current_environment(), "REVISOR_NODE_ROOT");
    if (configured && !configured->empty()) return node_path::resolve({*configured});
    std::string directory = cli::executable_directory();
    while (!directory.empty()) {
        const auto package = read_text(node_path::join({directory, "package.json"}));
        if (package) {
            const auto parsed = parse(*package);
            if (parsed && parsed->is_object() && parsed->contains("name") && (*parsed)["name"] == "@ludiars/revisor")
                return directory;
        }
        const std::string parent = node_path::dirname(directory);
        if (parent == directory) break;
        directory = parent;
    }
    return "";
}

// ---- credentials ----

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

// ---- small pieces ----

Json capture_failed_test_output(const std::string& stdout_text, const std::string& stderr_text) {
    const auto trim_end = [](const std::string& text) {
        const auto cps = js::code_points(text);
        std::size_t keep = cps.size();
        while (keep > 0 && js::is_js_space(cps[keep - 1])) --keep;
        // Rebuild the byte prefix of the first `keep` code points.
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < keep; ++i) {
            const char32_t cp = cps[i];
            bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        }
        return text.substr(0, bytes);
    };
    std::vector<std::string> sections;
    if (!js::trim(stdout_text).empty()) sections.push_back("--- stdout ---\n" + trim_end(stdout_text));
    if (!js::trim(stderr_text).empty()) sections.push_back("--- stderr ---\n" + trim_end(stderr_text));
    if (sections.empty()) return nullptr;
    std::string joined = sections[0];
    for (std::size_t i = 1; i < sections.size(); ++i) joined += "\n\n" + sections[i];
    const std::string text = logic::redact_secret_lines(joined);
    constexpr std::size_t kMax = 12 * 1024;
    Json output = Json::object();
    if (text.size() <= kMax) {
        output["text"] = text;
        output["truncated"] = false;
        return output;
    }
    std::string tail = js::decode_utf8_lossy(std::string_view(text).substr(text.size() - kMax));
    const std::size_t first_break = tail.find('\n');
    std::string from_line_start = first_break == std::string::npos ? tail : tail.substr(first_break + 1);
    static const std::string replacement = "\xEF\xBF\xBD";
    std::size_t skip = 0;
    while (from_line_start.compare(skip, replacement.size(), replacement) == 0) skip += replacement.size();
    from_line_start.erase(0, skip);
    output["text"] = "[truncated: kept the last " + std::to_string(kMax) + " of " + std::to_string(text.size()) + " bytes]\n" +
                     from_line_start;
    output["truncated"] = true;
    return output;
}

Json setup_test_cases(const Json& test_cases) {
    Json out = Json::array();
    if (!test_cases.is_array()) return out;
    for (const Json& test_case : test_cases) {
        const Json* name = member(&test_case, "name");
        if (!js::is_string(name)) continue;
        const std::string trimmed = lower_ascii(js::trim(name->get<std::string>()));
        // /^(?:bootstrap|restore|configure|submodules|setup(?:-.+)?|install(?:-.+)?|.+-install)$/i
        // `.` excludes line terminators; trimmed names hold no leading/trailing ones.
        const auto no_terminator = [](std::string_view text) {
            return text.find('\n') == std::string_view::npos && text.find('\r') == std::string_view::npos &&
                   text.find("\xE2\x80\xA8") == std::string_view::npos && text.find("\xE2\x80\xA9") == std::string_view::npos;
        };
        bool match = trimmed == "bootstrap" || trimmed == "restore" || trimmed == "configure" || trimmed == "submodules" ||
                     trimmed == "setup" || trimmed == "install";
        for (const std::string_view prefix : {std::string_view("setup-"), std::string_view("install-")})
            if (!match && trimmed.size() > prefix.size() && trimmed.compare(0, prefix.size(), prefix) == 0 &&
                no_terminator(std::string_view(trimmed).substr(prefix.size())))
                match = true;
        if (!match && trimmed.size() > 8 && ends_with(trimmed, "-install") &&
            no_terminator(std::string_view(trimmed).substr(0, trimmed.size() - 8)))
            match = true;
        if (match) out.push_back(test_case);
    }
    return out;
}

std::vector<std::string> target_domain_names(const Json& target_domains) {
    std::vector<std::string> out;
    if (!target_domains.is_array()) return out;
    for (const Json& domain : target_domains) {
        const Json* name = domain.is_string() ? &domain : member(&domain, "name");
        if (!js::is_string(name)) continue;
        const std::string trimmed = js::trim(name->get<std::string>());
        if (trimmed.empty()) continue;
        if (std::find(out.begin(), out.end(), trimmed) == out.end()) out.push_back(trimmed);
    }
    return out;
}

Json experience_evidence_for(const std::string& worktree_path, const std::string& head_sha, const Json& run_ids) {
    std::set<std::string> ids;
    if (run_ids.is_array())
        for (const Json& id : run_ids)
            if (id.is_string()) ids.insert(id.get<std::string>());
    const std::string directory = node_path::join({worktree_path, ".augur", "runs"});
    const std::string jsonl = node_path::join({worktree_path, ".augur", "runs.jsonl"});
    std::vector<std::string> paths;
    if (file_exists(directory)) {
        std::error_code error;
        stdfs::directory_iterator it(lapilli::fs::from_utf8(node_path::resolve({directory})), error);
        if (error) throw std::runtime_error("ENOTDIR: not a directory, scandir");
        std::vector<std::string> names;
        for (; it != stdfs::directory_iterator(); it.increment(error)) {
            if (error) break;
            const std::u8string name = it->path().filename().u8string();
            names.emplace_back(name.begin(), name.end());
        }
        std::sort(names.begin(), names.end());
        for (const std::string& name : names) paths.push_back(node_path::join({directory, name}));
    } else if (file_exists(jsonl)) {
        paths.push_back(jsonl);
    }
    std::vector<Json> runs;
    bool unreadable = false;
    for (const std::string& path : paths) {
        auto text = read_text(path);
        if (!text) {
            unreadable = true;
            break;
        }
        for (const std::string& line : split_lines(*text)) {
            if (line.empty()) continue;
            auto value = parse(line);
            if (!value) continue;
            if (value->is_array())
                for (const Json& item : *value) runs.push_back(item);
            else runs.push_back(*value);
        }
    }
    if (unreadable) runs.clear();
    std::size_t count = 0;
    for (const Json& run : runs) {
        const Json* sha = member(&run, "headSha");
        if (!js::is_string(sha) || sha->get<std::string>() != head_sha) continue;
        if (!ids.empty()) {
            const Json* id = member(&run, "runId");
            if (!js::is_string(id) || !ids.count(id->get<std::string>())) continue;
        }
        const Json* evidence = member(&run, "evidence");
        if (js::is_array(evidence)) count += evidence->size();
    }
    Json out = Json::object();
    out["status"] = count > 0 ? "recorded" : "unverified";
    out["count"] = count;
    return out;
}

std::function<Json(const std::string&)> augur_bus_planner(const std::string& worktree_path) {
    std::optional<Json> config;
    if (auto text = read_text(node_path::join({worktree_path, ".augur", "tests.config.json"}))) config = parse(*text);
    const std::string ledger_path = node_path::join({worktree_path, ".augur", "tests.jsonl"});
    Json buses = Json::object();
    if (config && config->is_object()) {
        const Json* configured = member(&*config, "buses");
        if (configured != nullptr && (configured->is_object() || configured->is_array()) &&
            !(configured->is_array() && false))
            buses = *configured;
    }
    std::vector<Json> eligible;
    if (file_exists(ledger_path)) {
        for (const std::string& line : split_lines(read_text_or_throw(ledger_path))) {
            if (js::trim(line).empty()) continue;
            auto record = parse(line);
            if (!record) continue;
            const Json* status = member(&*record, "status");
            if (js::is_string(status) && (status->get<std::string>() == "active" || status->get<std::string>() == "probation"))
                eligible.push_back(*record);
        }
    }
    return [eligible = std::move(eligible), buses = std::move(buses)](const std::string& domain) {
        std::vector<const Json*> own;
        for (const Json& record : eligible)
            if (record_in_domain(record, domain)) own.push_back(&record);
        Json units = Json::array();
        const bool any_bus = std::any_of(own.begin(), own.end(), [](const Json* record) { return bus_of(*record).has_value(); });
        if (!any_bus) {
            Json unit = Json::object();
            unit["bundle"] = "domain:" + domain;
            unit["bus"] = nullptr;
            unit["database"] = false;
            units.push_back(std::move(unit));
            return units;
        }
        std::vector<std::pair<std::optional<std::string>, std::vector<const Json*>>> groups;
        for (const Json* record : own) {
            const auto bus = bus_of(*record);
            auto found = std::find_if(groups.begin(), groups.end(), [&](const auto& group) { return group.first == bus; });
            if (found == groups.end()) {
                groups.emplace_back(bus, std::vector<const Json*>{});
                found = groups.end() - 1;
            }
            found->second.push_back(member(record, "id"));
        }
        std::stable_sort(groups.begin(), groups.end(), [](const auto& left, const auto& right) {
            return js::locale_compare(left.first.value_or(""), right.first.value_or("")) < 0;
        });
        for (const auto& [bus, ids] : groups) {
            Json unit = Json::object();
            unit["bundle"] = "ids:" + joined_sorted_ids(ids);
            unit["bus"] = bus ? Json(*bus) : Json(nullptr);
            unit["database"] = bus.has_value() && passes_test_credentials(buses.is_object() ? member(&buses, *bus) : nullptr);
            units.push_back(std::move(unit));
        }
        return units;
    };
}

std::optional<int> submodule_retry_delay(const std::string& command, const std::vector<std::string>& args,
                                         const Json& result, int attempt, const std::string& platform) {
    if (platform != "win32") return std::nullopt;
    const std::string portable = [&] {
        std::string text = command;
        std::replace(text.begin(), text.end(), '\\', '/');
        return text;
    }();
    const std::string name = js::to_lower_case(portable.substr(portable.rfind('/') == std::string::npos ? 0 : portable.rfind('/') + 1));
    if (name != "git" && name != "git.exe") return std::nullopt;
    if (args.size() < 2 || args[0] != "submodule" || args[1] != "update") return std::nullopt;
    const Json* exit_code = member(&result, "exitCode");
    if (exit_code == nullptr || !exit_code->is_number()) return std::nullopt;
    const double code = exit_code->get<double>();
    if (std::floor(code) != code || code <= 0 || js::truthy(member(&result, "ok"))) return std::nullopt;
    const Json* stderr_text = member(&result, "stderr");
    if (!js::is_string(stderr_text) || stderr_text->get<std::string>().find("getaddrinfo() thread failed to start") == std::string::npos)
        return std::nullopt;
    if (attempt == 1) return 2000;
    if (attempt == 2) return 8000;
    return std::nullopt;
}

bool tests_passed(const Json& results) {
    if (!results.is_array() || results.empty()) return false;
    for (const Json& result : results) {
        const Json* status = member(&result, "status");
        if (!js::is_string(status)) return false;
        const std::string value = status->get<std::string>();
        if (value != "passed" && value != "skipped") return false;
    }
    return true;
}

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

std::string resolve_anatomia_cli(const Json& anatomia_folder) {
    if (!anatomia_folder.is_string() || js::trim(anatomia_folder.get<std::string>()).empty())
        throw std::runtime_error("Anatomia folder is not configured");
    const std::string folder = node_path::resolve({anatomia_folder.get<std::string>()});
    const std::string cli_path = node_path::join({folder, "bin", "anatomia.mjs"});
    if (!file_exists(cli_path)) throw std::runtime_error("ENOENT: no such file or directory, access '" + cli_path + "'");
    std::cerr << "[anatomia] anatomiaFolder resolved to " << json_string(Json(folder)) << "\n";
    return cli_path;
}

// ---- the sequence ----

Json configured_process(const Json& test, const std::string& cwd, const EnvList& env, const std::string& platform) {
    Json out = Json::object();
    const std::string command = test.value("command", std::string());
    Json args = test.contains("args") ? test["args"] : Json::array();
    if (platform != "win32" || is_git_command(command)) {
        out["command"] = command;
        out["args"] = args;
    } else {
        std::optional<std::string> comspec;
        for (const auto& [key, value] : env)
            if (key == "ComSpec") comspec = value;
        if (!comspec) comspec = lapilli::process::env_get(lapilli::process::current_environment(), "ComSpec");
        out["command"] = comspec.value_or("cmd.exe");
        Json wrapped = Json::array({"/d", "/s", "/c", command});
        for (const Json& arg : args) wrapped.push_back(arg);
        out["args"] = wrapped;
    }
    out["cwd"] = cwd;
    out["timeoutMs"] = test.contains("timeoutMs") ? test["timeoutMs"] : Json(nullptr);
    return out;
}

Json augur_outcome(const std::string& domain, const Json& result, double duration_ms, double timeout_ms) {
    const std::string name = "動作ブロック (" + domain + ")";
    const auto output_of = [&] {
        return capture_failed_test_output(js::to_string(member(&result, "stdout") ? member(&result, "stdout") : nullptr),
                                          js::to_string(member(&result, "stderr") ? member(&result, "stderr") : nullptr));
    };
    const auto exit_code = [&]() -> Json {
        const Json* code = member(&result, "exitCode");
        return code == nullptr ? Json(nullptr) : *code;
    };
    if (js::truthy(member(&result, "timedOut"))) {
        Json row = Json::object();
        row["name"] = name;
        row["domain"] = domain;
        row["status"] = "error";
        row["total"] = 0;
        row["passed"] = 0;
        row["failed"] = 0;
        row["durationMs"] = duration_ms;
        row["runId"] = nullptr;
        row["exitCode"] = nullptr;
        row["reason"] = name + " は " + format_three_significant(timeout_ms / 60'000) + " 分の持ち時間で打ち切られました";
        Json output = output_of();
        if (!output.is_null()) row["output"] = output;
        return row;
    }
    const Json* stdout_value = member(&result, "stdout");
    const std::string stdout_text = js::nullish(stdout_value) ? std::string() : js::to_string(stdout_value);
    const auto record = parse(stdout_text);
    if (record && js::truthy(member(&*record, "runId")) && js::truthy(member(&*record, "summary"))) {
        const Json* status = member(&*record, "status");
        const bool passed = js::equals(status, "passed");
        Json row = Json::object();
        row["name"] = name;
        row["domain"] = domain;
        row["status"] = passed ? "passed" : js::equals(status, "failed") ? "failed" : "error";
        const Json* summary = member(&*record, "summary");
        for (const char* key : {"total", "passed", "failed"}) {
            const Json* value = summary->is_object() ? member(summary, key) : nullptr;
            if (value != nullptr) row[key] = *value;
        }
        const Json* duration = member(&*record, "durationMs");
        row["durationMs"] = js::nullish(duration) ? Json(duration_ms) : *duration;
        row["runId"] = *member(&*record, "runId");
        const Json code = exit_code();
        if (member(&result, "exitCode") != nullptr) row["exitCode"] = code;
        if (!passed) {
            Json output = output_of();
            if (!output.is_null()) row["output"] = output;
        }
        return row;
    }
    const std::string trimmed = js::trim(stdout_text);
    const bool empty_bundle = [&] {
        auto parsed = parse(trimmed);
        return parsed && parsed->is_object() && member(&*parsed, "empty") != nullptr && (*parsed)["empty"] == true;
    }();
    const Json* code = member(&result, "exitCode");
    const bool exit_three = code != nullptr && code->is_number() && code->get<double>() == 3;
    if (exit_three || (js::truthy(member(&result, "ok")) && (trimmed.empty() || empty_bundle))) {
        Json row = Json::object();
        row["name"] = name;
        row["domain"] = domain;
        row["status"] = "skipped";
        row["total"] = 0;
        row["passed"] = 0;
        row["failed"] = 0;
        row["durationMs"] = duration_ms;
        row["runId"] = nullptr;
        if (code != nullptr) row["exitCode"] = *code;
        row["reason"] = domain + " に登録テストが無い";
        return row;
    }
    Json row = Json::object();
    row["name"] = name;
    row["domain"] = domain;
    row["status"] = "error";
    row["total"] = 0;
    row["passed"] = 0;
    row["failed"] = 0;
    row["durationMs"] = duration_ms;
    row["runId"] = nullptr;
    row["exitCode"] = js::nullish(code) ? Json(nullptr) : *code;
    row["reason"] = domain + " の動作ブロックを実行できませんでした";
    Json output = output_of();
    if (!output.is_null()) row["output"] = output;
    return row;
}

Json run_registered_tests(const CheckOptions& options, const Json& test_cases, const EnvList& env,
                          const EnvList& database_env) {
    if (!test_cases.is_array() || test_cases.empty()) throw std::runtime_error("リポジトリに登録テストがありません");
    const EnvList test_env = registered_test_environment(env);
    const EnvList database_test_env = spread_env(test_env, database_env);
    const std::string platform = platform_of(options);
    Json results = Json::array();
    for (const Json& test : test_cases) {
        const std::string name = js::to_string(member(&test, "name"));
        if (options.on_check_started) {
            Json event = Json::object();
            event["name"] = test.contains("name") ? test["name"] : Json(nullptr);
            options.on_check_started(event);
        }
        const double started_at = now_ms();
        const bool database = member(&test, "database") != nullptr && test["database"] == true;
        const EnvList& child_env = database ? database_test_env : test_env;
        const Json invocation =
            configured_process(test, test_cwd(options.worktree_path, test.value("cwd", std::string(""))), child_env, platform);
        std::vector<std::string> args;
        for (const Json& arg : invocation["args"]) args.push_back(arg.is_string() ? arg.get<std::string>() : js::to_string(&arg));
        const long long timeout_ms =
            invocation["timeoutMs"].is_number() ? invocation["timeoutMs"].get<long long>() : 10LL * 60'000;
        ProcessResult result;
        for (int attempt = 1;; ++attempt) {
            result = run(invocation["command"].get<std::string>(), args, invocation["cwd"].get<std::string>(), child_env,
                         timeout_ms);
            const auto delay =
                submodule_retry_delay(invocation["command"].get<std::string>(), args, process_json(result), attempt, platform);
            if (!delay) break;
            if (options.wait) options.wait(*delay);
            else std::this_thread::sleep_for(std::chrono::milliseconds(*delay));
        }
        Json outcome = Json::object();
        outcome["name"] = test.contains("name") ? test["name"] : Json(nullptr);
        outcome["status"] = result.ok ? "passed" : "failed";
        outcome["exitCode"] = result.exit_code ? Json(*result.exit_code) : Json(nullptr);
        outcome["durationMs"] = elapsed_since(started_at);
        if (!result.ok) {
            Json output = capture_failed_test_output(result.stdout_text, result.stderr_text);
            if (!output.is_null()) outcome["output"] = output;
        }
        (void)name;
        results.push_back(outcome);
        reported(options, outcome);
    }
    return results;
}

Json run_planned_tests(const CheckOptions& options) {
    if (!options.test_cases.is_array() || options.test_cases.empty())
        throw std::runtime_error("リポジトリに登録テストがありません");
    const EnvList raw_env = env_of(options);
    const EnvList database_env = test_database_environment(raw_env);
    const EnvList env = registered_test_environment(raw_env);
    const bool ledger_present = file_exists(node_path::join({options.worktree_path, ".augur", "tests.jsonl"}));
    const Json* plan = options.plan.is_null() ? nullptr : &options.plan;
    const Json* code_domain_required = member(member(plan, "changeProfile"), "codeDomainRequired");
    const bool registered_non_code = code_domain_required != nullptr && code_domain_required->is_boolean() &&
                                     !code_domain_required->get<bool>() && target_domain_names(options.target_domains).empty();
    if (ledger_present && !registered_non_code) {
        Json setup_results = Json::array();
        bool setup_ok = true;
        for (const Json& test_case : setup_test_cases(options.test_cases)) {
            Json results = run_registered_tests(options, Json::array({test_case}), env, database_env);
            Json result = results[0];
            result["setup"] = true;
            const bool passed = result["status"] == "passed";
            setup_results.push_back(std::move(result));
            if (!passed) {
                setup_ok = false;
                break;
            }
        }
        if (!setup_ok) return setup_results;
        Json bundles = run_augur_domain_bundles(options, env, database_env);
        Json all = report_outcomes(options, bundles);
        for (const Json& result : setup_results) all.push_back(result);
        return all;
    }
    const Json selected = logic::selected_test_cases(plan, options.test_cases);
    const Json executed = selected.empty() ? Json::array() : run_registered_tests(options, selected, env, database_env);
    Json results = executed;
    for (const Json& skipped : logic::skipped_test_outcomes(plan)) results.push_back(skipped);
    if (ledger_present) {
        for (Json& result : results) {
            result["augurLedgerPresent"] = true;
            result["testSelectionMode"] = "registered-non-code";
        }
    } else if (!results.empty()) {
        results[0]["advisory"] = "Augur 台帳未整備 (全体スイートを実行)";
    }
    for (std::size_t i = executed.size(); i < results.size(); ++i) reported(options, results[i]);
    return results;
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
    const double started_at = now_ms();
    const ProcessResult result = run(node_program(), args, options.worktree_path, env, 10LL * 60'000);
    const auto answer = result.ok ? parse(result.stdout_text) : std::nullopt;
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
    const double started_at = now_ms();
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
    if (result.exit_code == std::optional<int>(0)) report = parse(result.stdout_text);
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
    check["durationMs"] = now_ms() - started_at;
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

Json run_cpp_checked_tests(const CheckOptions& options) {
    Json results = Json::array();
    const Json code = run_cpp_code_checks(options);
    if (!code.is_null()) {
        reported(options, code);
        results.push_back(code);
    }
    const Json dependencies = run_native_dependency_check(options);
    if (!dependencies.is_null()) {
        reported(options, dependencies);
        results.push_back(dependencies);
    }
    for (const Json& test : run_planned_tests(options)) results.push_back(test);
    return results;
}

Json run_secure_planned_tests(const CheckOptions& options) {
    const std::string name = "Praesidium security preflight";
    started(options, name);
    const EnvList env = env_of(options);
    std::vector<std::string> args{node_path::join({node_root(), "src", "praesidium", "cli.mjs"}), "--repo",
                                  options.worktree_path};
    if (!options.merge_base.empty()) {
        args.emplace_back("--base");
        args.push_back(options.merge_base);
    }
    const ProcessResult scan = run(node_program(), args, options.worktree_path, env, 60LL * 60'000);
    std::optional<Json> report = scan.exit_code ? parse(scan.stdout_text) : std::nullopt;
    if (!report) {
        Json fallback = Json::object();
        fallback["status"] = "error";
        fallback["reason"] = "security inspection failed";
        report = fallback;
    }
    const Json* reported_status = member(&*report, "status");
    std::string status = "error";
    if (js::is_string(reported_status)) {
        const std::string value = reported_status->get<std::string>();
        if (value == "passed" || value == "failed" || value == "error") status = value;
    }
    Json result = Json::object();
    result["name"] = name;
    result["status"] = status;
    const Json* duration = member(&*report, "durationMs");
    result["durationMs"] = js::nullish(duration) ? Json(0) : *duration;
    result["exitCode"] = status == "passed" ? 0 : status == "failed" ? 1 : 2;
    result["security"] = *report;
    if (status != "passed") result["reason"] = "Praesidium blocked unsafe or unverified code";
    std::vector<std::string> advisories;
    const Json* coverage = member(&*report, "coverage");
    const Json* unanalyzed = member(coverage, "nativeNotAnalyzed");
    if (js::is_array(unanalyzed) && !unanalyzed->empty())
        advisories.push_back("Praesidium: " + std::to_string(unanalyzed->size()) +
                             " ファイルは審査ホストで静的解析できなかったため、字句規則を適用しました");
    const Json* host_reports = member(coverage, "nativeHostReports");
    if (host_reports != nullptr && host_reports->is_number() && std::floor(host_reports->get<double>()) == host_reports->get<double>() &&
        host_reports->get<double>() > 0)
        advisories.push_back("Praesidium: host package ヘッダ内で完結した analyzer report " +
                             js::number_to_string(host_reports->get<double>()) + " 件を記録のみとしました (失敗にはしていません)");
    if (!advisories.empty()) {
        std::string text = advisories[0];
        for (std::size_t i = 1; i < advisories.size(); ++i) text += " / " + advisories[i];
        result["advisory"] = text;
    }
    if (status != "passed") {
        Json summary = Json::object();
        for (const char* key : {"reason", "reasonCode", "findings", "checks"})
            if (const Json* value = member(&*report, key)) summary[key] = *value;
        result["output"] = limited_output(json_string(summary), 8000);
    }
    reported(options, result);
    Json results = Json::array({result});
    if (status != "passed") return results;
    for (const Json& next : run_cpp_checked_tests(options)) results.push_back(next);
    return results;
}

} // namespace revisor::worker
