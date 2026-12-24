// Domain: native-parity
#include "tools/quiz_runner.hpp"

#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "quiz/quiz.hpp"
#include "quiz/quiz_service.hpp"
#include "quiz/quiz_store.hpp"
#include "worker/review_flow.hpp"

#include "lapilli/json.hpp"

#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;

const Json* arg(const Json& args, std::size_t index) { return index < args.size() ? &args[index] : nullptr; }

std::vector<std::string> strings(const Json* value) {
    std::vector<std::string> out;
    if (value != nullptr && value->is_array())
        for (const Json& item : *value) out.push_back(js::to_string(&item));
    return out;
}

Json string_array(const std::vector<std::string>& values) {
    Json out = Json::array();
    for (const std::string& value : values) out.push_back(value);
    return out;
}

/** The scripted world of one QuizService: records, a clock and the auxiliary model's replies. */
struct World {
    std::mutex mutex;
    double now_ms = 0;
    long long next_id = 0;
    Json repositories = Json::array();
    Json pull_requests = Json::array();
    std::deque<Json> replies;
    Json prompts = Json::array();
    Json logs = Json::array();
    std::unique_ptr<quiz::QuizStore> store;
    std::unique_ptr<quiz::QuizService> service;
};

World* g_world = nullptr;

void open_world(const Json& options) {
    if (g_world != nullptr) {
        g_world->service.reset();
        g_world->store.reset();
        delete g_world;
    }
    g_world = new World();
    World& world = *g_world;
    world.now_ms = js::to_number(js::get(&options, "nowMs"));
    if (const Json* value = js::get(&options, "repositories"); js::is_array(value)) world.repositories = *value;
    if (const Json* value = js::get(&options, "pullRequests"); js::is_array(value)) world.pull_requests = *value;
    quiz::QuizStoreOptions store_options;
    store_options.path = js::to_string(js::get(&options, "path"));
    store_options.now = [&world] {
        std::lock_guard lock(world.mutex);
        return worker::iso_from_ms(static_cast<long long>(world.now_ms));
    };
    store_options.create_id = [&world] {
        std::lock_guard lock(world.mutex);
        return "attempt-" + std::to_string(++world.next_id);
    };
    world.store = std::make_unique<quiz::QuizStore>(std::move(store_options));
    quiz::QuizServiceOptions service_options;
    service_options.store = world.store.get();
    service_options.list_repositories = [&world] {
        std::lock_guard lock(world.mutex);
        return world.repositories;
    };
    service_options.get_repository = [&world](const std::string& name) -> Json {
        std::lock_guard lock(world.mutex);
        for (const Json& entry : world.repositories)
            if (js::equals(js::get(&entry, "repository"), name)) return entry;
        return nullptr;
    };
    service_options.list_pull_requests = [&world] {
        std::lock_guard lock(world.mutex);
        return world.pull_requests;
    };
    service_options.review = [&world](const quiz::QuizReviewRequest& request) -> Json {
        std::lock_guard lock(world.mutex);
        Json seen = Json::object();
        seen["cwd"] = request.cwd;
        seen["prompt"] = request.prompt;
        seen["readOnly"] = request.read_only;
        seen["purpose"] = request.purpose;
        seen["effort"] = request.effort;
        seen["timeoutMs"] = request.timeout_ms;
        world.prompts.push_back(seen);
        if (world.replies.empty()) throw std::runtime_error("no scripted reply");
        Json reply = world.replies.front();
        world.replies.pop_front();
        if (js::equals(js::get(&reply, "throw"), "yes")) throw std::runtime_error(js::to_string(js::get(&reply, "message")));
        return reply;
    };
    service_options.now_ms = [&world] {
        std::lock_guard lock(world.mutex);
        return world.now_ms;
    };
    if (const Json* since = js::get(&options, "since"); js::is_string(since)) service_options.since = since->get<std::string>();
    service_options.log = [&world](const std::string& event, const Json& fields) {
        std::lock_guard lock(world.mutex);
        Json entry = Json::object();
        entry["event"] = event;
        entry["fields"] = fields;
        world.logs.push_back(entry);
    };
    world.service = std::make_unique<quiz::QuizService>(std::move(service_options));
}

World& world() {
    if (g_world == nullptr) throw std::runtime_error("no quiz world");
    return *g_world;
}

Json request_error(const quiz::QuizRequestError& error) {
    Json out = Json::object();
    out["name"] = "QuizRequestError";
    out["status"] = error.status();
    out["message"] = error.what();
    return out;
}

Json call(const std::string& name, const Json& args) {
    const Json* a0 = arg(args, 0);
    const Json* a1 = arg(args, 1);
    const Json* a2 = arg(args, 2);
    const Json empty = Json::object();
    const Json& options = a1 != nullptr ? *a1 : empty;
    if (name == "validateQuestions") {
        const Json* allowed = js::get(&options, "allowedEvidence");
        return quiz::validate_questions(
            a0, js::nullish(allowed) ? std::nullopt : std::optional<std::vector<std::string>>(strings(allowed)));
    }
    if (name == "publicQuiz") return quiz::public_quiz(*a0);
    if (name == "validateAttempt") return quiz::validate_attempt(a0);
    if (name == "scoreAttempt") return quiz::score_attempt(*a0, *a1);
    if (name == "jstDate") return quiz::jst_date(js::to_number(a0));
    if (name == "isQuizDate") return quiz::is_quiz_date(a0);
    if (name == "dayNumber") return quiz::day_number(js::to_string(a0));
    if (name == "dailyRepositoryOrder") return quiz::daily_repository_order(*a0, js::to_string(a1));
    if (name == "pickFeatureDocs") {
        return string_array(quiz::pick_feature_docs(strings(a0), js::to_string(a1),
                                                    a2 == nullptr ? quiz::kMaxFeatureDocs
                                                                  : static_cast<std::size_t>(js::to_number(a2))));
    }
    if (name == "isMergeQuizSubject") {
        const Json* since = js::get(&options, "since");
        return quiz::is_merge_quiz_subject(a0, js::is_string(since) ? since->get<std::string>() : quiz::kDefaultQuizSince);
    }
    if (name == "mergeQuizCandidates") {
        const Json* since = js::get(&options, "since");
        const Json* limit = js::get(&options, "limit");
        return quiz::merge_quiz_candidates(*a0, js::is_string(since) ? since->get<std::string>() : quiz::kDefaultQuizSince,
                                           strings(js::get(&options, "existingIds")),
                                           limit == nullptr ? quiz::kMaxSweepStarts
                                                            : static_cast<std::size_t>(js::to_number(limit)));
    }
    if (name == "boundDocuments") {
        return quiz::bound_documents(*a0, a1 == nullptr ? quiz::kMaxMaterialChars
                                                        : static_cast<std::size_t>(js::to_number(a1)));
    }
    if (name == "collectDailyMaterial") {
        return quiz::collect_daily_material(*js::get(a0, "repository"), js::to_string(js::get(a0, "date")),
                                            quiz::default_quiz_git());
    }
    if (name == "collectMergeMaterial") {
        return quiz::collect_merge_material(*js::get(a0, "repository"), *js::get(a0, "pullRequest"),
                                            quiz::default_quiz_git());
    }
    if (name == "evidencePaths") return string_array(quiz::evidence_paths(*a0));
    if (name == "quizPrompt") return quiz::quiz_prompt(*a0);
    if (name == "parseQuizReply") return quiz::parse_quiz_reply(a0);
    if (name == "resolveQuizDbPath") {
        lapilli::process::EnvList list;
        if (a0 != nullptr && a0->is_object())
            for (const auto& [key, value] : a0->items())
                if (value.is_string()) list.emplace_back(key, value.get<std::string>());
        return quiz::resolve_quiz_db_path(cli::Env(std::move(list)));
    }
    // ---- the service world ----
    if (name == "world.open") {
        open_world(*a0);
        return true;
    }
    if (name == "world.setNow") {
        std::lock_guard lock(world().mutex);
        world().now_ms = js::to_number(a0);
        return true;
    }
    if (name == "world.setPullRequests") {
        std::lock_guard lock(world().mutex);
        world().pull_requests = *a0;
        return true;
    }
    if (name == "world.queueReply") {
        std::lock_guard lock(world().mutex);
        world().replies.push_back(*a0);
        return true;
    }
    if (name == "world.prompts") {
        std::lock_guard lock(world().mutex);
        return world().prompts;
    }
    if (name == "world.logs") {
        std::lock_guard lock(world().mutex);
        return world().logs;
    }
    if (name == "world.close") {
        if (g_world != nullptr) {
            g_world->service.reset();
            g_world->store.reset();
            delete g_world;
            g_world = nullptr;
        }
        return true;
    }
    if (name == "service.settled") {
        world().service->settled();
        return nullptr;
    }
    if (name == "service.recoverInterrupted") {
        world().service->recover_interrupted();
        return nullptr;
    }
    if (name == "store.get") return world().store->get(js::to_string(a0));
    if (name == "store.list") return world().store->list(std::nullopt, a0);
    if (name == "store.listAttempts") return world().store->list_attempts(js::to_string(a0));
    if (name == "store.createIfAbsent") {
        const quiz::CreateResult made = world().store->create_if_absent(*a0);
        Json out = Json::object();
        out["created"] = made.created;
        out["quiz"] = made.quiz;
        return out;
    }
    if (name == "store.update") {
        const Json patch = *a1;
        return world().store->update(js::to_string(a0), [&patch](const Json&) { return patch; });
    }
    if (name.rfind("quizService.", 0) == 0) {
        if (auto value = world().service->call(name, args)) return *value;
    }
    throw std::runtime_error("unknown call " + name);
}

} // namespace

int run_quiz_protocol() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        const Json message = lapilli::json::parse(line);
        Json answer = Json::object();
        try {
            answer["value"] = call(message.value("call", std::string()), message.value("args", Json::array()));
        } catch (const quiz::QuizRequestError& error) {
            answer["error"] = request_error(error);
        } catch (const js::ThrownError& error) {
            answer["error"] = Json{{"name", error.name()}, {"message", error.what()}};
        } catch (const std::exception& error) {
            answer["error"] = Json{{"name", "Error"}, {"message", error.what()}};
        }
        std::cout << lapilli::json::stringify(answer) << "\n" << std::flush;
    }
    if (g_world != nullptr) {
        g_world->service.reset();
        g_world->store.reset();
        delete g_world;
        g_world = nullptr;
    }
    return 0;
}

} // namespace revisor::tools
