// Domain: review-plan
#include "worker/reviewer.hpp"

#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "cli/file_lock.hpp"
#include "cli/service_log.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/node_path.hpp"
#include "common/node_process.hpp"
#include "lapilli/fs.hpp"
#include "worker/codex_runtime.hpp"
#include "worker/support.hpp"

#include <iostream>
#include <stdexcept>

namespace revisor::worker {

using namespace detail;

namespace {

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool is_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/** /literal/i on lowered text (the literal written in lower case). */
bool has(const std::string& lowered, std::string_view literal) { return lowered.find(literal) != std::string::npos; }

/** /\bliteral\b/i for a literal that starts and ends with word characters. */
bool has_word(const std::string& lowered, std::string_view literal) {
    std::size_t at = lowered.find(literal);
    while (at != std::string::npos) {
        const bool before = at == 0 || !is_word_char(lowered[at - 1]);
        const std::size_t end = at + literal.size();
        const bool after = end >= lowered.size() || !is_word_char(lowered[end]);
        if (before && after) return true;
        at = lowered.find(literal, at + 1);
    }
    return false;
}

/** /rate[_ -]?limit/i. */
bool has_rate_limit(const std::string& lowered) {
    return has(lowered, "ratelimit") || has(lowered, "rate_limit") || has(lowered, "rate limit") ||
           has(lowered, "rate-limit");
}

/** /you(?:'ve| have) hit your limit/i. */
bool has_hit_limit(const std::string& lowered) {
    return has(lowered, "you've hit your limit") || has(lowered, "you have hit your limit");
}

Json with_reviewer(Json result, const std::string& reviewer) {
    result["reviewer"] = reviewer;
    return result;
}

Json run_single_reviewer(const ReviewerRun& options) {
    const std::string reviewer = options.reviewer.is_null() ? std::string("null") : js::to_string(&options.reviewer);
    const std::string active = forced_reviewer_for(&options.forced_model).value_or(reviewer);
    std::optional<std::string> session_id;
    if (active == "claude-opus") session_id = cli::new_random_uuid();
    InvocationOptions invocation_options;
    invocation_options.read_only = options.read_only;
    invocation_options.purpose = options.purpose;
    invocation_options.effort = options.forced_effort.empty() ? options.effort : options.forced_effort;
    invocation_options.session_id = session_id;
    invocation_options.forced_model = options.forced_model;
    const Json invocation = reviewer_invocation(active, invocation_options);
    std::vector<std::string> args;
    for (const Json& arg : invocation["args"]) args.push_back(arg.get<std::string>());
    Json result = run_codex_aware_cli(invocation["name"].get<std::string>(), args, options.cwd, options.prompt,
                                      options.timeout_ms, std::nullopt);
    if (result.value("ok", false) || active != "claude-opus") return result;
    if (!claude_session_capacity_unavailable(options.cwd, *session_id, home_directory())) return result;
    const std::string stderr_text = result["stderr"].is_string() ? result["stderr"].get<std::string>() : "";
    result["stderr"] = js::trim(stderr_text + "\nClaude capacity unavailable: rate_limit (HTTP 429)");
    return result;
}

} // namespace

std::string model_for_purpose(const std::string& reviewer_id, const std::string& purpose) {
    if (purpose != "review" && purpose != "auxiliary")
        throw std::runtime_error("Unsupported reviewer purpose '" + purpose + "'.");
    if (reviewer_id == "claude-opus") return purpose == "review" ? "opus" : "sonnet";
    if (reviewer_id == "codex-sol") return purpose == "review" ? "sol" : "luna";
    throw std::runtime_error("Unsupported reviewer '" + reviewer_id + "'.");
}

std::optional<std::string> forced_reviewer_for(const Json* model) {
    const auto normalized = cli::config::normalize_forced_review_model(model);
    if (normalized == "opus") return std::string("claude-opus");
    if (normalized == "sol") return std::string("codex-sol");
    return std::nullopt;
}

Json reviewer_invocation(const std::string& reviewer, const InvocationOptions& options) {
    const Json forced = options.purpose == "auxiliary" ? Json("") : options.forced_model;
    if (js::truthy(&forced) && forced_reviewer_for(&forced) != std::optional<std::string>(reviewer))
        throw std::runtime_error("Forced review model '" + js::to_string(&forced) + "' does not belong to reviewer '" +
                                 reviewer + "'.");
    const std::string default_role = model_for_purpose(reviewer, options.purpose);
    const auto normalized = cli::config::normalize_forced_review_model(&forced);
    const std::string role = normalized && !normalized->empty() ? *normalized : default_role;
    Json out = Json::object();
    if (reviewer == "claude-opus") {
        Json args = Json::array({"--model", role, "--effort", options.effort, "--permission-mode",
                                 options.read_only ? "plan" : "acceptEdits"});
        if (options.session_id && !options.session_id->empty()) {
            args.push_back("--session-id");
            args.push_back(*options.session_id);
        }
        args.push_back("--print");
        out["name"] = "claude";
        out["args"] = args;
        return out;
    }
    if (reviewer == "codex-sol") {
        Json args = Json::array({"exec", "--model", role, "-c", "model_reasoning_effort=" + options.effort});
        for (const std::string& arg :
             codex_sandbox_args(options.read_only, options.env ? *options.env : process_env(), options.platform))
            args.push_back(arg);
        args.push_back("-");
        out["name"] = "codex";
        out["args"] = args;
        return out;
    }
    throw std::runtime_error("Unsupported reviewer '" + reviewer + "'.");
}

std::string reviewer_for_provider(const Json* provider, const std::string& fallback_reviewer,
                                  bool opposite_model_review_enabled) {
    if (!opposite_model_review_enabled) return fallback_reviewer;
    if (js::equals(provider, "codex")) return "claude-opus";
    if (js::equals(provider, "claude")) return "codex-sol";
    return fallback_reviewer;
}

std::string alternate_reviewer(const std::string& reviewer) {
    if (reviewer == "claude-opus") return "codex-sol";
    if (reviewer == "codex-sol") return "claude-opus";
    throw std::runtime_error("Unsupported reviewer '" + reviewer + "'.");
}

bool reviewer_capacity_unavailable(const Json& result) {
    if (js::truthy(member(&result, "ok"))) return false;
    const Json* out_value = member(&result, "stdout");
    const Json* err_value = member(&result, "stderr");
    const std::string lowered = ascii_lower((js::nullish(out_value) ? std::string() : js::to_string(out_value)) + "\n" +
                                            (js::nullish(err_value) ? std::string() : js::to_string(err_value)));
    return has(lowered, "monthly spend limit") || has_hit_limit(lowered) || has_rate_limit(lowered) ||
           has_word(lowered, "429") || has(lowered, "quota") || has(lowered, "usage limit") ||
           has(lowered, "credit balance") || has(lowered, "overloaded") || has(lowered, "process timed out");
}

std::string configured_forced_review_model(const EnvList& env) {
    try {
        const Json settings = cli::config::read_settings(cli::Env(env));
        return cli::config::normalize_forced_review_model(member(&settings, "forcedReviewModel")).value_or("");
    } catch (...) {
        return "";
    }
}

std::string configured_forced_review_effort(const EnvList& env) {
    try {
        const Json settings = cli::config::read_settings(cli::Env(env));
        const Json* value = member(&settings, "forcedReviewEffort");
        return cli::config::is_forced_review_effort(value) ? value->get<std::string>() : std::string();
    } catch (...) {
        // A review worker must remain usable when optional settings are unreadable.
        return "";
    }
}

std::string home_directory() {
    const EnvList env = process_env();
    if (auto home = env_value(env, node_process::is_windows() ? "USERPROFILE" : "HOME"); home && !home->empty()) return *home;
    return node_process::account_home_directory();
}

std::string claude_session_log_path(const std::string& cwd, const std::string& session_id, const std::string& home) {
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f'); };
    bool valid = session_id.size() == 36;
    for (std::size_t i = 0; valid && i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) valid = session_id[i] == '-';
        else valid = hex(session_id[i]);
    }
    if (valid) valid = session_id[14] >= '1' && session_id[14] <= '5';
    if (valid) {
        const char variant = static_cast<char>(session_id[19] | 0x20);
        valid = variant == '8' || variant == '9' || variant == 'a' || variant == 'b';
    }
    if (!valid) throw std::runtime_error("Claude session id is invalid.");
    std::string project = node_path::resolve({cwd});
    for (char& c : project)
        if (c == ':' || c == '\\' || c == '/') c = '-';
    return node_path::join({home, ".claude", "projects", project, session_id + ".jsonl"});
}

bool claude_session_capacity_unavailable(const std::string& cwd, const std::string& session_id, const std::string& home) {
    try {
        const std::string path = claude_session_log_path(cwd, session_id, home);
        const std::string content =
            js::decode_utf8_lossy(lapilli::fs::read_file_or_throw(lapilli::fs::from_utf8(path), std::size_t{1} << 31));
        for (const std::string& line : split_lines(content)) {
            if (js::trim(line).empty()) continue;
            auto value = try_parse(line);
            if (!value) continue;
            if (js::equals(member(&*value, "error"), "rate_limit")) return true;
            const Json* status = member(&*value, "apiErrorStatus");
            if (status != nullptr && status->is_number() && status->get<double>() == 429) return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

Json run_reviewer(const ReviewerRun& options) {
    if (options.purpose != "auxiliary") return run_single_reviewer(options);
    ReviewerRun selected = options;
    if (js::nullish(&selected.reviewer)) selected.reviewer = "codex-sol";
    selected.forced_model = "";
    selected.forced_effort.clear();
    const std::string reviewer = selected.reviewer.get<std::string>();
    Json first = run_single_reviewer(selected);
    if (js::truthy(member(&first, "ok")) || !reviewer_capacity_unavailable(first)) return with_reviewer(first, reviewer);
    const std::string next = alternate_reviewer(reviewer);
    Json detail = Json::object();
    detail["from"] = reviewer;
    detail["to"] = next;
    cli::service_log(cli::Env::current(), std::cerr, "auxiliary_model_capacity_fallback", detail);
    selected.reviewer = next;
    return with_reviewer(run_single_reviewer(selected), next);
}

Json reviewer_failure_summary(const Json* stage, const Json* result) {
    const Json* err_value = member(result, "stderr");
    const Json* out_value = member(result, "stdout");
    const std::string lowered = ascii_lower((js::is_string(err_value) ? err_value->get<std::string>() : "") + "\n" +
                                            (js::is_string(out_value) ? out_value->get<std::string>() : ""));
    std::string category = "unknown";
    // A failed one-shot preparation has no child exit code. Never echo the role or provider output.
    const bool unresolved = js::equals(err_value, "model_role_unresolved:sol") ||
                            js::equals(err_value, "model_role_unresolved:luna") ||
                            js::equals(err_value, "model_role_unresolved:astra") ||
                            js::equals(err_value, "model_role_unresolved:fable");
    const Json* code = member(result, "exitCode");
    if (unresolved && code && code->is_null() && js::equals(out_value, "")) category = "launch";
    else if (has(lowered, "process timed out") || has_word(lowered, "etimedout")) category = "timeout";
    else if (has_rate_limit(lowered) || has_word(lowered, "429") || has(lowered, "quota") || has(lowered, "usage limit") ||
             has(lowered, "credit balance") || has(lowered, "overloaded") || has(lowered, "monthly spend limit") ||
             has_hit_limit(lowered))
        category = "capacity";
    else if (has_word(lowered, "401") || has(lowered, "unauthorized") || has(lowered, "authentication failed") ||
             has(lowered, "not logged in") || has(lowered, "login required") || has(lowered, "invalid api key"))
        category = "authentication";
    else if (has_word(lowered, "enoent") || has(lowered, "command not found") ||
             has(lowered, "is not recognized as an internal or external command"))
        category = "launch";
    else if (has_word(lowered, "eacces") || has_word(lowered, "eperm") || has(lowered, "permission denied"))
        category = "permission";
    Json out = Json::object();
    out["stage"] = js::equals(stage, "investigation") || js::equals(stage, "review") ? *stage : Json("unknown");
    const Json* reviewer = member(result, "reviewer");
    out["reviewer"] = js::equals(reviewer, "claude-opus") || js::equals(reviewer, "codex-sol") ? *reviewer : Json("unknown");
    const Json* exit_code = member(result, "exitCode");
    out["exitCode"] = is_safe_integer(exit_code) ? *exit_code : Json(nullptr);
    out["category"] = category;
    return out;
}

std::string reviewer_failure_error(const Json* stage, const Json* result) {
    const Json summary = reviewer_failure_summary(stage, result);
    try {
        Json detail = summary;
        cli::service_log(cli::Env::current(), std::cerr, "reviewer_invocation_failed", detail, "warn");
    } catch (...) {
    }
    const std::string summary_stage = summary["stage"].get<std::string>();
    const std::string prefix =
        summary_stage == "investigation" ? "Review investigation failed" : "Opposite-model reviewer failed";
    const std::string exit_code = summary["exitCode"].is_null() ? std::string("unknown") : js::to_string(&summary["exitCode"]);
    return prefix + "; output was withheld from the Check Run. [stage=" + summary_stage +
           "; reviewer=" + summary["reviewer"].get<std::string>() + "; category=" + summary["category"].get<std::string>() +
           "; exitCode=" + exit_code + "]";
}

} // namespace revisor::worker
