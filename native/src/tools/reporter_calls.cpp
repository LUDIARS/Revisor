// Domain: native-parity
#include "tools/reporter_calls.hpp"

#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "worker/local_reporter.hpp"

#include <memory>
#include <stdexcept>

namespace revisor::tools {
namespace {

using lapilli::Json;
using namespace revisor::worker;

const Json* arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }

const Json* key(const Json* object, const char* name) {
    if (object == nullptr || !object->is_object()) return nullptr;
    auto it = object->find(name);
    return it == object->end() ? nullptr : &*it;
}

std::string str(const Json* value) { return value != nullptr && value->is_string() ? value->get<std::string>() : ""; }

Json error_json(const std::exception& error) {
    if (const auto* thrown = dynamic_cast<const js::ThrownError*>(&error))
        return Json{{"name", thrown->name()}, {"message", thrown->what()}};
    return Json{{"name", "Error"}, {"message", error.what()}};
}

/** The id as an object key: strings as they are, anything else as JS would turn it into a key. */
std::string id_key(const Json& id) { return id.is_string() ? id.get<std::string>() : js::to_string(&id); }

struct Session {
    Json records = Json::object();
    Json log = Json::array();
    int ticks = 0;

    void record(Json entry) { log.push_back(std::move(entry)); }

    Json get(const Json& id) {
        record(Json{{"op", "get"}, {"id", id}});
        auto it = records.find(id_key(id));
        return it == records.end() ? Json(nullptr) : *it;
    }

    void update(const Json& id, const Json& patch) {
        record(Json{{"op", "update"}, {"id", id}, {"patch", patch}});
        const std::string name = id_key(id);
        auto it = records.find(name);
        if (it == records.end()) throw std::runtime_error("Local PR '" + name + "' was not found.");
        js::spread_into(*it, patch);
    }

    Json update_with(const Json& id, const std::function<Json(const Json&)>& create_patch) {
        const std::string name = id_key(id);
        auto it = records.find(name);
        if (it == records.end()) throw std::runtime_error("Local PR '" + name + "' was not found.");
        const Json patch = create_patch(*it);
        record(Json{{"op", "updateWith"}, {"id", id}, {"patch", patch}});
        js::spread_into(records[name], patch);
        return records[name];
    }

    /** 2026-12-01T00:MM:SS.000Z, one second later on every call. */
    std::string tick() {
        ++ticks;
        auto two = [](int value) { return std::string(value < 10 ? "0" : "") + std::to_string(value); };
        return "2026-12-01T00:" + two(ticks / 60) + ":" + two(ticks % 60) + ".000Z";
    }
};

void callback(Session& session, const Json* mode, Json entry) {
    session.record(std::move(entry));
    if (js::equals(mode, "throw")) throw std::runtime_error("callback failed");
}

Json reporter_session(const Json& input) {
    auto session = std::make_shared<Session>();
    if (const Json* records = key(&input, "records"); records != nullptr && records->is_object())
        session->records = *records;
    const bool events = js::truthy(key(&input, "events"));
    const Json* options = key(&input, "options");

    ReporterStore store;
    store.get_pull_request = [session](const Json& id) { return session->get(id); };
    store.update_pull_request = [session](const Json& id, const Json& patch) { session->update(id, patch); };
    store.update_pull_request_with = [session](const Json& id, const std::function<Json(const Json&)>& fn) {
        return session->update_with(id, fn);
    };
    if (events) {
        store.append_pull_request_event = [session](const Json& id, const Json& event) {
            session->record(Json{{"op", "append"}, {"id", id}, {"event", event}});
        };
    }
    const Clock clock = [session] { return session->tick(); };

    ReporterOptions reporter_options;
    reporter_options.now = clock;
    if (const Json* mode = key(options, "afterCompleted")) {
        const Json copy = *mode;
        reporter_options.after_completed = [session, copy](const Json& id) {
            callback(*session, &copy, Json{{"op", "afterCompleted"}, {"id", id}});
        };
    }
    if (const Json* mode = key(options, "notifyCompletion")) {
        const Json copy = *mode;
        reporter_options.notify_completion = [session, copy](const Json& pr) {
            callback(*session, &copy, Json{{"op", "notifyCompletion"}, {"pullRequest", pr}});
        };
    }
    if (const Json* mode = key(options, "notifyReviewStatus")) {
        const Json copy = *mode;
        reporter_options.notify_review_status = [session, copy](const std::string& event, const Json& pr) {
            callback(*session, &copy, Json{{"op", "notifyReviewStatus"}, {"event", event}, {"pullRequest", pr}});
        };
    }
    const Json requeue_mode = key(&input, "requeue") == nullptr ? Json("record") : *key(&input, "requeue");
    const auto requeue = [session, requeue_mode](const Json& reserved) {
        callback(*session, &requeue_mode, Json{{"op", "requeue"}, {"pullRequest", reserved}});
    };
    const Json* notify_mode = key(&input, "notify");
    RiskNotify notify;
    if (notify_mode != nullptr) {
        const Json copy = *notify_mode;
        notify = [session, copy](const std::string& event, const Json& pr) {
            session->record(Json{{"op", "notify"}, {"event", event}, {"pullRequest", pr}});
            if (js::equals(&copy, "throw")) throw std::runtime_error("notify failed");
            return js::to_string(&copy);
        };
    }

    Json results = Json::array();
    std::unique_ptr<LocalPrReporter> reporter;
    try {
        reporter = std::make_unique<LocalPrReporter>(store, reporter_options);
    } catch (const std::exception& error) {
        return Json{{"error", error_json(error)}};
    }
    const Json* steps = key(&input, "steps");
    if (steps != nullptr && steps->is_array()) {
        for (const Json& step : *steps) {
            const std::string method = str(key(&step, "method"));
            const Json no_args = Json::array();
            const Json& args = key(&step, "args") != nullptr ? *key(&step, "args") : no_args;
            const Json undefined_arg(Json::value_t::discarded);
            const Json& a0 = args.size() > 0 ? args[0] : undefined_arg;
            const Json& a1 = args.size() > 1 ? args[1] : undefined_arg;
            Json outcome = Json::object();
            try {
                if (method == "queued") reporter->queued(a0);
                else if (method == "running") reporter->running(a0);
                else if (method == "reviewStageStarted") reporter->review_stage_started(a0);
                else if (method == "reviewCiStarted") reporter->review_ci_started(a0);
                else if (method == "reviewCiResult") reporter->review_ci_result(a0);
                else if (method == "reviewStageCompleted") reporter->review_stage_completed(a0);
                else if (method == "narrativeReconciled") reporter->narrative_reconciled(a0, a1);
                else if (method == "completed") reporter->completed(a0);
                else if (method == "failed") reporter->failed(a0);
                else if (method == "notifyRiskOnce")
                    notify_risk_once(store, a0, js::to_string(&a1), notify, clock);
                else if (method == "handleRiskReassessment")
                    outcome["value"] = handle_risk_reassessment(store, a0, a1.is_discarded() ? nullptr : &a1, requeue,
                                                                notify, clock);
                else throw std::runtime_error("unknown step " + method);
            } catch (const std::exception& error) {
                outcome["error"] = error_json(error);
            }
            results.push_back(outcome);
        }
    }
    return Json{{"results", results}, {"records", session->log}, {"store", session->records}};
}

Json risk_system_call(const Json* input) {
    Json calls = Json::array();
    const Json* answers = key(input, "answers");
    std::size_t index = 0;
    const RiskTransport transport = [&](const std::string& url, const std::string& body) -> std::optional<HttpAnswer> {
        calls.push_back(Json{{"url", url}, {"body", js::parse_json(body)}});
        const Json* answer = answers != nullptr && answers->is_array() && index < answers->size() ? &(*answers)[index++] : nullptr;
        if (answer == nullptr || js::truthy(key(answer, "fail"))) return std::nullopt;
        HttpAnswer out;
        out.status = static_cast<int>(js::to_number(key(answer, "status")));
        out.body = str(key(answer, "body"));
        return out;
    };
    const std::string result =
        notify_risk_system(key(input, "baseUrl"), key(input, "event"), key(input, "pullRequest"), transport);
    return Json{{"result", result}, {"calls", calls}};
}

} // namespace

std::optional<Json> reporter_call(const std::string& name, const Json& args) {
    const Json* a0 = arg(args, 0);
    const Json* a1 = arg(args, 1);
    const Json* a2 = arg(args, 2);
    if (name == "pullRequestLifecycleMessage") return Json(pull_request_lifecycle_message(a0, a1));
    if (name == "pullRequestLifecycleTone") return Json(pull_request_lifecycle_tone(a0));
    if (name == "failedVerificationTargets") return failed_verification_targets(a0);
    if (name == "retryReviewScope") return retry_review_scope(a0, a1, a2);
    if (name == "conflictResolutionAfterReview") return Json(conflict_resolution_after_review(a0));
    if (name == "riskNoticeText") return Json(risk_notice_text(a0, a1));
    if (name == "notifyRiskSystem") return risk_system_call(a0);
    if (name == "pendingReviewProjection") return pending_review_projection();
    if (name == "reporterSession") return reporter_session(a0 == nullptr ? Json::object() : *a0);
    return std::nullopt;
}

} // namespace revisor::tools
