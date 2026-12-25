// Domain: review-gate
#include "worker/augur_checks.hpp"

#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/numbers.hpp"
#include "lapilli/fs.hpp"
#include "worker/check_options.hpp"
#include "worker/db_credentials.hpp"
#include "worker/node_tools.hpp"
#include "worker/process.hpp"
#include "worker/registered_tests.hpp"
#include "worker/support.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <future>
#include <set>

namespace revisor::worker {

using namespace detail;

namespace {

namespace stdfs = std::filesystem;

/** fs.readFileSync(path, "utf8"), throwing when the path cannot be read as a file. */
std::string read_text_or_throw(const std::string& path) {
    auto text = read_text(path);
    if (!text) throw std::runtime_error("EISDIR: illegal operation on a directory, read");
    return *text;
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

} // namespace

Json run_augur_domain_bundles(const CheckOptions& options, const EnvList& env, const EnvList& database_env, TestUnits& chain) {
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
    std::vector<std::string> names;
    for (const Unit& unit : units) names.push_back(augur_block_name(unit.domain, unit.unit));
    chain.plan(names);
    const std::string node = node_program();
    const EnvList database_unit_env = spread_env(env, database_env);
    std::vector<std::future<Json>> running;
    for (std::size_t i = 0; i < units.size(); ++i) {
        running.push_back(std::async(std::launch::async, [&, i, unit = units[i]]() {
            chain.begin(i);
            const double started_at = static_cast<double>(js::now_millis());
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
            Json outcome = augur_outcome(names[i], process_result_json(result), elapsed_since(started_at),
                                         static_cast<double>(options.augur_block_timeout_ms));
            chain.end(i, outcome);
            return outcome;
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
            auto value = try_parse(line);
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
    if (auto text = read_text(node_path::join({worktree_path, ".augur", "tests.config.json"}))) config = try_parse(*text);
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
            auto record = try_parse(line);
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
    const auto record = try_parse(stdout_text);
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
        auto parsed = try_parse(trimmed);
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

} // namespace revisor::worker
