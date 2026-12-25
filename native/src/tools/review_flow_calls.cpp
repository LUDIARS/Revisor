// Domain: native-parity
#include "tools/review_flow_calls.hpp"

#include "cli/context.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "lapilli/fs.hpp"
#include "worker/review_flow.hpp"
#include "worker/review_runner.hpp"

#include <concepts>
#include <filesystem>
#include <fstream>
#include <map>

namespace revisor::tools {
namespace {

using lapilli::Json;
namespace stdfs = std::filesystem;

const Json* arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }

const Json* key(const Json* object, const char* name) {
    if (object == nullptr || !object->is_object()) return nullptr;
    auto it = object->find(name);
    return it == object->end() ? nullptr : &*it;
}

std::string str(const Json* value) { return value != nullptr && value->is_string() ? value->get<std::string>() : ""; }

Json undefined() { return Json(Json::value_t::discarded); }

/** The scripted operations one call runs on. */
class Script {
public:
    explicit Script(const Json* script) {
        if (const Json* queues = key(script, "queues")) queues_ = *queues;
        if (const Json* defaults = key(script, "defaults")) defaults_ = *defaults;
    }

    /** The next item of `op`: its queue in order, then its default. */
    Json take(const std::string& op) {
        const Json* queue = key(&queues_, op.c_str());
        std::size_t& index = positions_[op];
        if (queue != nullptr && queue->is_array() && index < queue->size()) return (*queue)[index++];
        const Json* fallback = key(&defaults_, op.c_str());
        return fallback == nullptr ? Json::object() : *fallback;
    }

    void record(Json entry) { records_.push_back(std::move(entry)); }

    /** Runs `op` with `options`: records it, writes the item's files, throws or answers. */
    Json perform(const std::string& op, const Json& options) {
        Json entry = Json::object();
        entry["op"] = op;
        entry["options"] = options;
        record(entry);
        return finish(op, take(op), options);
    }

    Json finish(const std::string& op, const Json& item, const Json& options) {
        if (const Json* write = key(&item, "write"); write != nullptr && write->is_object()) {
            std::string base = str(key(&options, "cwd"));
            if (base.empty()) base = str(key(&options, "worktreePath"));
            for (const auto& [path, text] : write->items()) {
                const stdfs::path target = lapilli::fs::from_utf8(base) / lapilli::fs::from_utf8(path);
                stdfs::create_directories(target.parent_path());
                std::ofstream out(target, std::ios::binary);
                out << (text.is_string() ? text.get<std::string>() : std::string());
            }
        }
        if (const Json* thrown = key(&item, "throw")) throw js::ThrownError("Error", js::to_string(thrown));
        (void)op;
        const Json* result = key(&item, "result");
        return result == nullptr ? undefined() : *result;
    }

    const Json& records() const { return records_; }

private:
    Json queues_ = Json::object();
    Json defaults_ = Json::object();
    std::map<std::string, std::size_t> positions_;
    Json records_ = Json::array();
};

/** { result } or { error }, with the script's records. */
template <std::invocable Fn>
Json scripted_answer(Script& script, Fn&& body) {
    Json out = Json::object();
    try {
        Json result = body();
        if (!result.is_discarded()) out["result"] = result;
    } catch (const js::ThrownError& error) {
        out["error"] = Json{{"name", error.name()}, {"message", error.what()}};
    } catch (const std::exception& error) {
        out["error"] = Json{{"name", "Error"}, {"message", error.what()}};
    }
    out["records"] = script.records();
    return out;
}

worker::HttpTransport scripted_transport(Script& script) {
    return [&script](const std::string& method, const std::string& url, const std::string&, std::chrono::milliseconds,
                     worker::HttpFailure* failure) -> std::optional<worker::HttpAnswer> {
        Json entry = Json::object();
        entry["op"] = "transport";
        entry["method"] = method;
        entry["url"] = url;
        script.record(entry);
        const Json item = script.take("transport");
        if (const Json* thrown = key(&item, "throw")) {
            if (failure != nullptr) failure->message = js::to_string(thrown);
            return std::nullopt;
        }
        const Json* result = key(&item, "result");
        worker::HttpAnswer answer;
        if (const Json* status = key(result, "status"); status != nullptr && status->is_number())
            answer.status = status->get<int>();
        answer.body = str(key(result, "body"));
        return answer;
    };
}

/** The scripted tests operation: each check of its answer goes to the two callbacks first. */
Json scripted_tests(Script& script, const Json& options, const std::function<void(const Json&)>& on_started,
                    const std::function<void(const Json&)>& on_result) {
    const Json result = script.perform("tests", options);
    if (result.is_array())
        for (const Json& check : result) {
            if (on_started) on_started(check);
            if (on_result) on_result(check);
        }
    return result;
}

worker::RunnerDeps scripted_runner_deps(Script& script, const Json& input) {
    worker::RunnerDeps deps;
    deps.cwd = str(key(&input, "cwd"));
    lapilli::process::EnvList env;
    if (const Json* values = key(&input, "env"); values != nullptr && values->is_object())
        for (const auto& [name, value] : values->items())
            if (value.is_string()) env.emplace_back(name, value.get<std::string>());
    deps.env = cli::Env(std::move(env));
    if (const Json* timeout = key(&input, "reviewerTimeoutMs"); timeout != nullptr && timeout->is_number())
        deps.reviewer_timeout_ms = timeout->get<long long>();
    if (const Json* threshold = key(&input, "complexityDropThreshold"); threshold != nullptr && threshold->is_number())
        deps.complexity_drop_threshold = threshold->get<double>();
    deps.run_review = [&script](const Json& options) { return script.perform("review", options); };
    deps.run_security = [&script](const Json& options) { return script.perform("security", options); };
    deps.run_tests = [&script](const Json& options, const worker::RecordCall& on_started,
                               const worker::RecordCall& on_result) {
        return scripted_tests(script, options, on_started, on_result);
    };
    deps.analyze = [&script](const Json& options) { return script.perform("analyze", options); };
    deps.initial_analyze = [&script](const Json& options) { return script.perform("initialAnalyze", options); };
    if (js::truthy(key(key(&input, "script"), "schedule"))) {
        deps.schedule_work = [&script](const Json& work, const Json& options, const worker::ProgressCall& on_progress) {
            Json entry = Json::object();
            entry["op"] = "schedule";
            entry["work"] = work;
            entry["options"] = options;
            script.record(entry);
            on_progress(Json{{"type", "stage-start"}, {"at", "2026-01-01T00:00:00.000Z"}});
            const std::string stage = str(key(&work, "stage"));
            const Json* stage_options = key(&work, "options");
            const Json options_value = stage_options == nullptr ? Json::object() : *stage_options;
            if (stage == worker::review_work_stage::test)
                return scripted_tests(
                    script, options_value,
                    [&](const Json& check) { on_progress(Json{{"type", "ci-start"}, {"check", check}, {"at", "2026-01-01T00:00:01.000Z"}}); },
                    [&](const Json& check) { on_progress(Json{{"type", "ci-result"}, {"check", check}, {"at", "2026-01-01T00:00:02.000Z"}}); });
            const std::string op = stage == worker::review_work_stage::analyze           ? "analyze"
                                   : stage == worker::review_work_stage::initial_analyze ? "initialAnalyze"
                                   : stage == worker::review_work_stage::review          ? "review"
                                                                                        : "security";
            return script.perform(op, options_value);
        };
    }
    // The script answers in one order.
    deps.run_both = [](const std::function<void()>& first, const std::function<void()>& second) {
        first();
        second();
    };
    deps.mutate_worktrees = [](const std::string&, const std::function<void()>& fn) { fn(); };
    deps.transport = scripted_transport(script);
    const auto event = [&script](const char* name) {
        return [&script, name](const Json& payload) {
            Json entry = Json::object();
            entry["event"] = name;
            entry["payload"] = payload;
            script.record(entry);
        };
    };
    deps.on_review_stage_completed = event("onReviewStageCompleted");
    deps.on_review_stage_started = event("onReviewStageStarted");
    deps.on_review_ci_started = event("onReviewCiStarted");
    deps.on_review_ci_result = event("onReviewCiResult");
    deps.on_narrative_reconciled = event("onNarrativeReconciled");
    deps.fetch_antipatterns = [&script](const std::string& cwd) {
        return script.perform("antipatterns", Json{{"cwd", cwd}});
    };
    return deps;
}

int int_or(const Json* value, int fallback) {
    return value != nullptr && value->is_number() ? value->get<int>() : fallback;
}

} // namespace

std::optional<Json> review_flow_call(const std::string& name, const Json& args) {
    using namespace worker;
    const Json* a0 = arg(args, 0);
    const Json* a1 = arg(args, 1);
    const Json* a2 = arg(args, 2);
    const Json* a3 = arg(args, 3);

    // ---- review-strategy ----
    if (name == "codeChangedLines") return Json(code_changed_lines(a0));
    if (name == "editedDomainCount") return Json(edited_domain_count(a0));
    if (name == "assertMeaningfulReviewDiff") {
        assert_meaningful_review_diff(a0);
        return undefined();
    }
    if (name == "selectReviewStrategy")
        return select_review_strategy(key(a0, "classification"), key(a0, "unifiedDiff"), key(a0, "analysis"),
                                      key(a0, "settings"));
    if (name == "investigationPrompt")
        return Json(investigation_prompt(key(a0, "request"), key(a0, "analysis"), key(a0, "unifiedDiff")));
    // ---- review-stage-progress ----
    if (name == "REVIEW_STAGES") return review_progress_stages();
    if (name == "DETERMINISTIC_REVIEW_STAGES") return deterministic_review_stages();
    if (name == "securityStageCompleted") return Json(security_stage_completed(a0));
    if (name == "stageProgressRecord") return stage_progress_record(a0);
    if (name == "reviewedHeadShaOf") return reviewed_head_sha_of(a0);
    if (name == "withCompletedStage") return with_completed_stage(a0, a1, a2, a3);
    if (name == "stagePayloadPresent") return Json(stage_payload_present(a0, a1));
    if (name == "completedStagesForHead") return completed_stages_for_head(a0, a1);
    if (name == "retainedStageProgress") return retained_stage_progress(a0, a1, a2);
    if (name == "retainedStageProjection") return retained_stage_projection(a0, a1);
    if (name == "stageProgressFromResult") return stage_progress_from_result(a0, a1, a2);
    // ---- verification-test-domains / test-autofix ----
    if (name == "verificationTestDomains") return verification_test_domains(a0, a1);
    if (name == "isTestAutofixEnabled") return Json(is_test_autofix_enabled(a0));
    if (name == "buildTestAutofixPrompt")
        return Json(build_test_autofix_prompt(key(a0, "request"), key(a0, "ci"), key(a0, "attempt"),
                                              key(a0, "maxAttempts")));
    if (name == "runTestAutofixLoop") {
        Script script(key(a0, "script"));
        return scripted_answer(script, [&] {
            const Json* initial = key(a0, "initialCi");
            return run_test_autofix_loop(
                initial == nullptr ? Json() : *initial,
                [&](const Json& ci, int attempt, int max_attempts) {
                    return script.perform("repair",
                                          Json{{"ci", ci}, {"attempt", attempt}, {"maxAttempts", max_attempts}});
                },
                [&] { return script.perform("tests", Json::object()); },
                int_or(key(a0, "maxAttempts"), kDefaultTestAutofixAttempts));
        });
    }
    // ---- plan-advisor ----
    if (name == "PLAN_ADVISORS") return plan_advisors();
    if (name == "resolveAugurCli") return Json(resolve_augur_cli(a0));
    if (name == "advisorRequest") return advisor_request(key(a0, "request"), key(a0, "plan"), key(a0, "testCases"));
    if (name == "parseAdvisorObjects") {
        Json out = Json::array();
        for (const std::string& object : parse_advisor_objects(a0)) out.push_back(object);
        return out;
    }
    if (name == "parseAdvisorResponse") return parse_advisor_response(a0);
    if (name == "advisePlan") {
        Script script(key(a0, "script"));
        Json input = a0 == nullptr ? Json::object() : *a0;
        input.erase("script");
        return scripted_answer(script, [&] {
            return advise_plan(
                input, [&](const Json& options) { return script.perform("review", options); },
                [&](const Json& options) { return script.perform("process", options); });
        });
    }
    // ---- pr-narrative ----
    if (name == "narrativePrompt")
        return Json(narrative_prompt(key(a0, "pullRequest"), key(a0, "commitSubjects"), key(a0, "diffText")));
    if (name == "sanitizeTitle") return sanitize_title(a0);
    if (name == "sanitizeExplanation") return sanitize_explanation(a0);
    if (name == "parseNarrative") return parse_narrative(a0);
    if (name == "applyNarrativeToBody")
        return Json(apply_narrative_to_body(a0, key(a1, "explanation"), key(a1, "previousTitle")));
    if (name == "reconcileNarrativeForReview") {
        Script script(key(a0, "script"));
        Json input = a0 == nullptr ? Json::object() : *a0;
        input.erase("script");
        const bool with_callback = !js::equals(key(a0, "withCallback"), "no");
        input.erase("withCallback");
        return scripted_answer(script, [&] {
            const std::function<void(const Json&)> on_reconciled = [&](const Json& payload) {
                script.record(Json{{"event", "onNarrativeReconciled"}, {"payload", payload}});
                const Json item = script.take("onReconciled");
                if (const Json* thrown = key(&item, "throw")) throw js::ThrownError("Error", js::to_string(thrown));
            };
            return reconcile_narrative_for_review(
                input, [&](const Json& options) { return script.perform("review", options); },
                with_callback ? &on_reconciled : nullptr,
                [&](const std::string& cwd, const Json& merge_base) {
                    return script.perform("subjects", Json{{"cwd", cwd}, {"mergeBase", merge_base}});
                });
        });
    }
    // ---- elegantia / concordia ----
    if (name == "normalizeAntipattern") return normalize_antipattern(a0);
    if (name == "fetchElegantiaAntipatterns") {
        Script script(key(a0, "script"));
        return scripted_answer(script, [&] {
            ElegantiaCache cache;
            ElegantiaFetch options;
            options.cwd = str(key(a0, "cwd"));
            if (const Json* base = key(a0, "baseUrl"); base != nullptr && base->is_string()) options.base_url = str(base);
            if (const Json* timeout = key(a0, "timeoutMs"); timeout != nullptr && timeout->is_number())
                options.timeout_ms = timeout->get<long long>();
            options.cache = &cache;
            const long long now = key(a0, "now") != nullptr ? key(a0, "now")->get<long long>() : 0;
            options.clock = [now] { return now; };
            options.transport = scripted_transport(script);
            Json first = fetch_elegantia_antipatterns(options);
            if (!js::truthy(key(a0, "twice"))) return first;
            return Json::array({first, fetch_elegantia_antipatterns(options)});
        });
    }
    if (name == "optionalConcordiaUrl") {
        const auto url = optional_concordia_url(str(a0), a1);
        return url ? Json(*url) : Json(nullptr);
    }
    if (name == "loadConcordiaContext") {
        Script script(key(a0, "script"));
        return scripted_answer(script, [&] {
            const Json* base = key(a0, "baseUrl");
            const std::optional<std::string> base_url =
                js::truthy(base) ? std::optional<std::string>(js::to_string(base)) : std::nullopt;
            return load_concordia_context(base_url, key(a0, "repository"), key(a0, "headRef"),
                                          scripted_transport(script));
        });
    }
    if (name == "targetDomainQuestion") return Json(target_domain_question(a0, a1));
    // ---- runner ----
    if (name == "runReviewWithCapacityFallback") {
        Script script(key(a1, "script"));
        return scripted_answer(script, [&] {
            return run_review_with_capacity_fallback(
                a0 == nullptr ? Json::object() : *a0, [&](const Json& options) { return script.perform("review", options); },
                key(a2, "forcedModel"));
        });
    }
    if (name == "runPrReview") {
        Script script(key(a0, "script"));
        return scripted_answer(script, [&] {
            const RunnerDeps deps = scripted_runner_deps(script, a0 == nullptr ? Json::object() : *a0);
            const Json* request = key(a0, "request");
            return run_pr_review(deps, request == nullptr ? Json::object() : *request);
        });
    }
    return std::nullopt;
}

} // namespace revisor::tools
