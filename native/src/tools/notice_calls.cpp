// Domain: native-parity
#include "tools/notice_calls.hpp"

#include "cli/config_store.hpp"
#include "cli/context.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "worker/notices.hpp"

#include <map>
#include <memory>

namespace revisor::tools {
namespace {

using lapilli::Json;
using namespace revisor::worker;

const Json* arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }
const Json* key(const Json* object, const char* name) { return js::get(object, name); }

/** The scripted POST of one call: records every request and answers from `answers`. */
struct Posts {
    Json records = Json::array();
    Json answers;
    std::size_t next = 0;

    NoticePost post() {
        return [this](const std::string& url, const std::string& body, std::chrono::milliseconds timeout) -> std::optional<int> {
            records.push_back(Json{{"url", url}, {"body", js::parse_json(body)}, {"timeoutMs", timeout.count()}});
            const Json* answer = answers.is_array() && next < answers.size() ? &answers[next++] : nullptr;
            if (answer == nullptr || js::truthy(key(answer, "fail"))) return std::nullopt;
            return static_cast<int>(js::to_number(key(answer, "status")));
        };
    }
};

Posts posts_of(const Json* input) {
    Posts posts;
    const Json* answers = key(input, "answers");
    posts.answers = answers != nullptr ? *answers : Json::array();
    return posts;
}

Json lines(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const std::string& value : values) out.push_back(value);
    return out;
}

cli::Env env_of(const Json* object) {
    lapilli::process::EnvList variables;
    if (object != nullptr && object->is_object()) {
        for (const auto& [name, value] : object->items()) {
            if (value.is_string()) variables.emplace_back(name, value.get<std::string>());
        }
    }
    return cli::Env(std::move(variables));
}

RepositoryNotifyDeps scripted_deps(const Json* input, Posts& posts) {
    RepositoryNotifyDeps deps;
    const Json secrets = key(input, "secrets") != nullptr ? *key(input, "secrets") : Json::object();
    deps.read_secret = [secrets](const std::string& name) -> std::optional<std::string> {
        const Json* value = js::get(&secrets, name);
        if (value != nullptr && value->is_object() && js::truthy(js::get(value, "throw"))) {
            throw std::runtime_error("secret unreadable");
        }
        if (value == nullptr || !value->is_string()) return std::nullopt;
        return value->get<std::string>();
    };
    const Json* concordia = key(input, "concordiaUrl");
    const std::optional<std::string> base = js::is_string(concordia) ? std::optional<std::string>(concordia->get<std::string>())
                                                                     : std::nullopt;
    deps.resolve_concordia_url = [base] { return base; };
    deps.post = posts.post();
    return deps;
}

/** deliverCompletionNotice over an in-memory store, as reporterSession's store records it. */
Json completion_delivery(const Json* input) {
    auto records = std::make_shared<Json>(key(input, "records") != nullptr ? *key(input, "records") : Json::object());
    auto log = std::make_shared<Json>(Json::array());
    int ticks = 0;
    const Clock now = [&ticks] {
        char buffer[64];
        ++ticks;
        std::snprintf(buffer, sizeof buffer, "2026-12-01T00:00:%02d.000Z", ticks);
        return std::string(buffer);
    };
    ReporterStore store;
    store.update_pull_request_with = [records, log](const Json& id, const std::function<Json(const Json&)>& create) {
        const std::string name = js::to_string(&id);
        if (!records->contains(name)) throw std::runtime_error("Local PR '" + name + "' was not found.");
        Json patch = create((*records)[name]);
        log->push_back(Json{{"op", "updateWith"}, {"id", id}, {"patch", patch}});
        js::spread_into((*records)[name], patch);
        return (*records)[name];
    };
    store.append_pull_request_event = [log](const Json& id, const Json& event) {
        log->push_back(Json{{"op", "append"}, {"id", id}, {"event", event}});
    };
    store.get_pull_request = [records](const Json& id) { return (*records)[js::to_string(&id)]; };
    store.update_pull_request = [](const Json&, const Json&) {};
    const std::string mode = js::to_string(key(input, "send"));
    Json sent = Json::array();
    const bool result = deliver_completion_notice(
        store, *key(input, "pullRequest"),
        [&](const Json& pull_request) {
            sent.push_back(pull_request);
            if (mode == "throw") throw std::runtime_error("send failed");
            return mode == "true";
        },
        now, [] { return std::string("attempt-1"); });
    return Json{{"result", result}, {"sent", sent}, {"log", *log}, {"store", *records}};
}

} // namespace

std::optional<Json> notice_call(const std::string& name, const Json& args) {
    const Json* a0 = arg(args, 0);
    if (name == "truncateContent") {
        const Json* max = arg(args, 1);
        return Json(truncate_content(js::nullish(a0) ? std::string() : js::to_string(a0),
                                     max != nullptr && max->is_number() ? max->get<std::size_t>() : 2000));
    }
    if (name == "sanitizeSlackText") return Json(sanitize_slack_text(a0));
    if (name == "outputTail") return output_tail(a0);
    if (name == "failedCheckLines") return lines(failed_check_lines(a0));
    if (name == "reviewErrorLines") return lines(review_error_lines(a0));
    if (name == "failureNextStepLines") return lines(failure_next_step_lines(js::truthy(key(a0, "hasFailedChecks"))));
    if (name == "reviewCompletionMessage") return Json(review_completion_message(*a0));
    if (name == "deliverCompletionNotice") return completion_delivery(a0);
    if (name == "optionalWebhookSecret") {
        const std::optional<std::string> value = cli::config::optional_webhook_secret(js::to_string(a0), env_of(arg(args, 1)));
        return value ? Json(*value) : Json(nullptr);
    }
    if (name == "optionalDiscordWebhookUrl") {
        const std::optional<std::string> value = cli::config::optional_discord_webhook_url(env_of(a0));
        return value ? Json(*value) : Json(nullptr);
    }

    Posts posts = posts_of(a0);
    Json result;
    if (name == "postDiscordWebhook") {
        const Json* username = key(a0, "username");
        result = post_discord_webhook(key(a0, "url"), key(a0, "text"),
                                      js::is_string(username) ? username->get<std::string>() : "Revisor", posts.post());
    } else if (name == "postSlackWebhook") {
        result = post_slack_webhook(key(a0, "url"), key(a0, "text"), posts.post());
    } else if (name == "notifyConcordia") {
        result = notify_concordia(key(a0, "baseUrl"), key(a0, "sessionId"), key(a0, "text"), posts.post());
    } else if (name == "notifyConcordiaChat") {
        result = notify_concordia_chat(key(a0, "baseUrl"), key(a0, "sessionId"), key(a0, "channel"),
                                       key(a0, "authorLabel"), key(a0, "text"), posts.post());
    } else if (name == "notifyPullRequestLifecycle") {
        result = notify_pull_request_lifecycle(key(a0, "event"), key(a0, "pullRequest"), key(a0, "baseUrl"), posts.post());
    } else if (name == "notifyPullRequestLifecycleWebhook") {
        result = notify_pull_request_lifecycle_webhook(key(a0, "event"), key(a0, "pullRequest"), key(a0, "url"),
                                                       posts.post());
    } else if (name == "notifyReviewCompletion") {
        result = notify_review_completion(key(a0, "pullRequest"), key(a0, "baseUrl"), posts.post());
    } else if (name == "deliverRepositoryNotifications") {
        const RepositoryNotifyDeps deps = scripted_deps(a0, posts);
        const Json* release = key(a0, "release");
        result = deliver_repository_notifications(key(a0, "targets"), key(a0, "text"),
                                                  release != nullptr ? *release : Json::object(), deps);
    } else if (name == "notifyRepositoryEvent") {
        const RepositoryNotifyDeps deps = scripted_deps(a0, posts);
        result = notify_repository_event(*key(a0, "event"), deps);
    } else {
        return std::nullopt;
    }
    return Json{{"result", result}, {"posts", posts.records}};
}

} // namespace revisor::tools
