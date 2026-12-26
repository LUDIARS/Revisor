// Domain: service-quiz
#include "quiz/quiz_service.hpp"

#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/leakage.hpp"
#include "worker/review_flow.hpp"
#include "worker/review_tools.hpp"

#include <chrono>
#include <cmath>
#include <future>

namespace revisor::quiz {

namespace {

Json failure_of(const std::string& code, const std::optional<std::string>& detail) {
    Json out = Json::object();
    out["code"] = code;
    out["detail"] = detail && !detail->empty() ? Json(js::slice_units(*detail, 300)) : Json(nullptr);
    return out;
}

Json member_or_null(const Json& value, const char* key) {
    const Json* found = js::get(&value, key);
    return js::nullish(found) ? Json(nullptr) : *found;
}

std::string message_of(const std::exception& error) { return error.what(); }

Json number_json(double value) {
    if (std::isfinite(value) && std::floor(value) == value && std::fabs(value) < 9e15) {
        return static_cast<std::int64_t>(value);
    }
    return value;
}

Json default_review(const QuizReviewRequest& request) {
    worker::ReviewerRun run;
    run.reviewer = nullptr;
    run.cwd = request.cwd;
    run.prompt = request.prompt;
    run.timeout_ms = request.timeout_ms;
    run.read_only = request.read_only;
    run.purpose = request.purpose;
    run.effort = request.effort;
    return worker::run_reviewer(run);
}

double wall_ms() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

} // namespace

QuizService::QuizService(QuizServiceOptions options) : options_(std::move(options)) {
    if (options_.store == nullptr) throw js::ThrownError("TypeError", "Quiz service requires a quiz store.");
    if (!options_.review) options_.review = default_review;
    if (!options_.collect_daily) {
        options_.collect_daily = [](const Json& repository, const std::string& date) {
            return collect_daily_material(repository, date, default_quiz_git());
        };
    }
    if (!options_.collect_merge) {
        options_.collect_merge = [](const Json& repository, const Json& pull_request) {
            return collect_merge_material(repository, pull_request, default_quiz_git());
        };
    }
    if (!options_.now_ms) options_.now_ms = wall_ms;
    if (!options_.log) options_.log = [](const std::string&, const Json&) {};
    if (!options_.list_repositories) options_.list_repositories = [] { return Json::array(); };
    if (!options_.get_repository) options_.get_repository = [](const std::string&) { return Json(nullptr); };
    if (!options_.list_pull_requests) options_.list_pull_requests = [] { return Json::array(); };
}

QuizService::~QuizService() { settled(); }

void QuizService::settled() {
    std::unique_lock lock(mutex_);
    settled_.wait(lock, [this] { return in_flight_.empty(); });
    std::vector<std::thread> finished = std::move(finished_);
    finished_.clear();
    lock.unlock();
    for (std::thread& thread : finished)
        if (thread.joinable()) thread.join();
}

bool QuizService::running() {
    std::lock_guard lock(mutex_);
    return !in_flight_.empty();
}

std::string QuizService::now_iso() const {
    return js::iso_time(static_cast<long long>(options_.now_ms()));
}

Json QuizService::list(const Json* kind, const Json* limit) {
    std::optional<std::string> wanted;
    if (!js::nullish(kind)) {
        if (!js::equals(kind, "daily") && !js::equals(kind, "merge")) {
            throw QuizRequestError(400, "kind must be daily or merge");
        }
        wanted = kind->get<std::string>();
    }
    Json out = Json::array();
    for (const Json& quiz : options_.store->list(wanted, limit)) {
        Json shown = public_quiz(quiz);
        js::erase_key(shown, "questions");
        shown["results"] = summary(js::to_string(js::get(&quiz, "id")));
        out.push_back(std::move(shown));
    }
    return out;
}

Json QuizService::get(const std::string& id) {
    const Json quiz = options_.store->get(id);
    if (quiz.is_null()) throw QuizRequestError(404, "quiz not found");
    return public_quiz(quiz);
}

Json QuizService::summary(const std::string& quiz_id) {
    double total = 0;
    std::int64_t respondents = 0;
    for (const Json& attempt : options_.store->list_attempts(quiz_id)) {
        if (js::truthy(js::get(&attempt, "retake"))) continue;
        ++respondents;
        total += js::to_number(js::get(&attempt, "correct"));
    }
    Json out = Json::object();
    out["respondents"] = respondents;
    out["averageCorrect"] = respondents == 0
        ? Json(nullptr)
        : number_json(js::math_round((total / static_cast<double>(respondents)) * 10) / 10);
    return out;
}

Json QuizService::request_daily(const Json* date, const Json* repository) {
    recover_interrupted();
    const std::string day = js::nullish(date) ? jst_date(options_.now_ms()) : js::to_string(date);
    const Json day_value(day);
    if (!js::is_string(js::nullish(date) ? &day_value : date) || !is_quiz_date(&day_value)) {
        throw QuizRequestError(400, "date must be YYYY-MM-DD");
    }
    const Json requested = js::nullish(repository) ? Json(nullptr) : *repository;
    if (!requested.is_null()) {
        const Json found = options_.get_repository(js::to_string(&requested));
        if (!js::truthy(&found)) throw QuizRequestError(404, "repository is not registered");
    }
    Json fields = Json::object();
    fields["id"] = daily_quiz_id(day);
    fields["kind"] = "daily";
    fields["date"] = day;
    fields["repository"] = requested;
    fields["title"] = "デイリークイズ " + day;
    const CreateResult made = options_.store->create_if_absent(fields);
    const std::string id = js::to_string(js::get(&made.quiz, "id"));
    std::shared_ptr<void> gate;
    if (made.created) gate = start(id, [this, day, requested] { return daily_material(day, requested); });
    Json out = Json::object();
    out["created"] = made.created;
    out["quiz"] = public_quiz(options_.store->get(id));
    return out;
}

Json QuizService::daily_material(const std::string& date, const Json& requested) {
    Json order = Json::array();
    if (js::truthy(&requested)) {
        const Json found = options_.get_repository(js::to_string(&requested));
        if (js::truthy(&found)) order.push_back(found);
    } else {
        order = daily_repository_order(options_.list_repositories(), date);
    }
    for (const Json& repository : order) {
        try {
            const Json material = options_.collect_daily(repository, date);
            if (js::truthy(&material)) {
                Json loaded = Json::object();
                loaded["material"] = material;
                loaded["repository"] = repository;
                return loaded;
            }
        } catch (const std::exception& error) {
            Json fields = Json::object();
            fields["repository"] = member_or_null(repository, "repository");
            fields["error"] = message_of(error);
            options_.log("quiz_material_unreadable", fields);
        }
    }
    return nullptr;
}

Json QuizService::sweep_merged() {
    recover_interrupted();
    const std::set<std::string> ids = options_.store->list_ids();
    const Json candidates = merge_quiz_candidates(options_.list_pull_requests(), options_.since,
                                                  std::vector<std::string>(ids.begin(), ids.end()));
    Json started = Json::array();
    std::vector<std::shared_ptr<void>> gates;
    for (const Json& pull_request : candidates) {
        const Json* number = js::get(&pull_request, "number");
        const Json* title = js::get(&pull_request, "title");
        Json shown = Json::object();
        shown["id"] = member_or_null(pull_request, "id");
        shown["number"] = js::nullish(number) ? Json(nullptr) : *number;
        shown["title"] = js::nullish(title) ? Json("") : *title;
        const std::string label = js::nullish(number) ? js::to_string(js::get(&pull_request, "id")) : js::to_string(number);
        const std::string heading = js::nullish(title) ? std::string() : js::to_string(title);
        Json fields = Json::object();
        fields["id"] = merge_quiz_id(pull_request);
        fields["kind"] = "merge";
        fields["repository"] = member_or_null(pull_request, "repository");
        if (js::get(&pull_request, "repository") == nullptr) fields.erase("repository");
        fields["pullRequest"] = shown;
        fields["title"] = js::slice_units(js::trim("マージ差分クイズ #" + label + " " + heading), 120);
        const CreateResult made = options_.store->create_if_absent(fields);
        if (!made.created) continue;
        const std::string id = js::to_string(js::get(&made.quiz, "id"));
        gates.push_back(start(id, [this, pull_request] { return merge_material(pull_request); }));
        started.push_back(id);
    }
    Json out = Json::object();
    out["started"] = started;
    return out;
}

Json QuizService::merge_material(const Json& pull_request) {
    const Json repository = options_.get_repository(js::to_string(js::get(&pull_request, "repository")));
    if (!js::truthy(&repository)) return nullptr;
    const Json material = options_.collect_merge(repository, pull_request);
    if (!js::truthy(&material)) return nullptr;
    Json loaded = Json::object();
    loaded["material"] = material;
    loaded["repository"] = repository;
    return loaded;
}

Json QuizService::retry(const std::string& id) {
    recover_interrupted();
    const Json quiz = options_.store->get(id);
    if (quiz.is_null()) throw QuizRequestError(404, "quiz not found");
    if (!js::equals(js::get(&quiz, "status"), "failed")) throw QuizRequestError(409, "only a failed quiz can be retried");
    const Json* attempts = js::get(&quiz, "attempts");
    if (attempts != nullptr && js::to_number(attempts) >= kMaxGenerationAttempts) {
        throw QuizRequestError(409, "generation already tried " + js::to_string(attempts) + " times");
    }
    Loader loader;
    if (js::equals(js::get(&quiz, "kind"), "daily")) {
        const std::string date = js::to_string(js::get(&quiz, "date"));
        const Json requested = member_or_null(quiz, "repository");
        loader = [this, date, requested] { return daily_material(date, requested); };
    } else {
        const Json wanted = member_or_null(*js::coalesce(js::get(&quiz, "pullRequest"), &quiz), "id");
        const bool has_subject = !js::nullish(js::get(&quiz, "pullRequest"));
        loader = [this, wanted, has_subject]() -> Json {
            const Json pull_requests = options_.list_pull_requests();
            if (pull_requests.is_array()) {
                for (const Json& entry : pull_requests) {
                    const Json* id = js::get(&entry, "id");
                    // `entry.id === quiz.pullRequest?.id`: undefined matches an entry without an id.
                    const bool same = has_subject ? (id != nullptr && js::strict_equals(id, &wanted)) : id == nullptr;
                    if (same) return merge_material(entry);
                }
            }
            return nullptr;
        };
    }
    const std::shared_ptr<void> gate = start(id, std::move(loader));
    return public_quiz(options_.store->get(id));
}

void QuizService::recover_interrupted() {
    const double cutoff = options_.now_ms() - kStaleGenerationMs;
    const Json limit = 200;
    for (const Json& quiz : options_.store->list(std::nullopt, &limit)) {
        if (!js::equals(js::get(&quiz, "status"), "generating")) continue;
        const std::string id = js::to_string(js::get(&quiz, "id"));
        {
            std::lock_guard lock(mutex_);
            if (in_flight_.count(id) != 0) continue;
        }
        const Json* updated = js::get(&quiz, "updatedAt");
        const auto updated_ms = js::is_string(updated) ? parse_time(updated->get<std::string>()) : std::nullopt;
        if (updated_ms && *updated_ms > cutoff) continue;
        options_.store->update(id, [](const Json& current) -> Json {
            if (!js::equals(js::get(&current, "status"), "generating")) return nullptr;
            Json patch = Json::object();
            patch["status"] = "failed";
            patch["failure"] = failure_of("interrupted", std::nullopt);
            return patch;
        });
    }
}

std::shared_ptr<void> QuizService::start(const std::string& id, Loader load_material) {
    {
        std::lock_guard lock(mutex_);
        if (in_flight_.count(id) != 0) return nullptr;
    }
    options_.store->update(id, [](const Json& current) {
        const Json* attempts = js::get(&current, "attempts");
        Json patch = Json::object();
        patch["status"] = "generating";
        patch["failure"] = nullptr;
        patch["attempts"] = number_json((js::nullish(attempts) ? 0.0 : js::to_number(attempts)) + 1);
        return patch;
    });
    auto release = std::make_shared<std::promise<void>>();
    std::shared_future<void> go = release->get_future().share();
    std::lock_guard lock(mutex_);
    waiting_.push_back(id);
    in_flight_[id] = std::thread([this, id, go, load_material = std::move(load_material)] {
        go.wait();
        take_turn(id);
        try {
            generate(id, load_material);
        } catch (const std::exception& error) {
            try {
                fail(id, "internal_error", message_of(error));
            } catch (...) {
            }
        } catch (...) {
            try {
                fail(id, "internal_error", std::nullopt);
            } catch (...) {
            }
        }
        std::lock_guard done(mutex_);
        --generating_;
        turn_.notify_all();
        const auto found = in_flight_.find(id);
        if (found != in_flight_.end()) {
            finished_.push_back(std::move(found->second));
            in_flight_.erase(found);
        }
        settled_.notify_all();
    });
    return std::shared_ptr<void>(nullptr, [release](void*) { release->set_value(); });
}

void QuizService::take_turn(const std::string& id) {
    std::unique_lock lock(mutex_);
    turn_.wait(lock, [&] { return generating_ < options_.max_generations && waiting_.front() == id; });
    waiting_.pop_front();
    ++generating_;
    // The next one in line may start too while there is room.
    turn_.notify_all();
}

Json QuizService::fail(const std::string& id, const std::string& code, const std::optional<std::string>& detail) {
    return options_.store->update(id, [&](const Json&) {
        Json patch = Json::object();
        patch["status"] = "failed";
        patch["failure"] = failure_of(code, detail);
        return patch;
    });
}

void QuizService::generate(const std::string& id, const Loader& load_material) {
    const Json loaded = load_material();
    if (!js::truthy(&loaded)) {
        fail(id, "no_material", std::nullopt);
        return;
    }
    const Json& material = loaded["material"];
    const Json& repository = loaded["repository"];
    QuizReviewRequest request;
    request.cwd = js::to_string(js::get(&repository, "rootPath"));
    request.prompt = quiz_prompt(material);
    const Json result = options_.review(request);
    if (!js::truthy(js::get(&result, "ok"))) {
        const Json* code = js::get(&result, "exitCode");
        fail(id, "model_failed", "exit " + (js::nullish(code) ? std::string("unknown") : js::to_string(code)));
        return;
    }
    const Json reply = parse_quiz_reply(js::get(&result, "stdout"));
    if (reply.is_null()) {
        fail(id, "unparseable_reply", std::nullopt);
        return;
    }
    const Json checked = validate_questions(&reply["questions"], evidence_paths(material));
    if (!js::truthy(js::get(&checked, "ok"))) {
        fail(id, "invalid_shape", js::to_string(js::get(&checked, "reason")));
        return;
    }
    Json scanned = Json::object();
    scanned["title"] = reply["title"];
    scanned["questions"] = checked["questions"];
    const Json leakage = logic::scan_text_for_leaks(lapilli::json::stringify(scanned, 1), "quiz");
    if (js::to_number(js::get(&leakage, "totalFindings")) > 0) {
        std::string rules;
        if (const Json* findings = js::get(&leakage, "findings"); js::is_array(findings)) {
            bool first = true;
            for (const Json& finding : *findings) {
                if (!first) rules += ",";
                first = false;
                rules += js::to_string(js::get(&finding, "rule"));
            }
        }
        fail(id, "leakage", rules);
        return;
    }
    const std::string title = reply["title"].get<std::string>();
    const std::string subject = title.empty() ? js::to_string(js::get(&material, "subject")) : title;
    options_.store->update(id, [&](const Json& current) {
        Json patch = Json::object();
        patch["status"] = "ready";
        patch["repository"] = member_or_null(material, "repository");
        patch["title"] = js::equals(js::get(&current, "kind"), "daily")
            ? Json("デイリークイズ " + js::to_string(js::get(&current, "date")) + " — " + subject)
            : member_or_null(current, "title");
        if (!js::equals(js::get(&current, "kind"), "daily") && js::get(&current, "title") == nullptr) patch.erase("title");
        patch["subject"] = member_or_null(material, "subject");
        patch["questions"] = checked["questions"];
        patch["readyAt"] = now_iso();
        patch["failure"] = nullptr;
        return patch;
    });
}

Json QuizService::submit_attempt(const std::string& id, const Json* body) {
    const Json quiz = options_.store->get(id);
    if (quiz.is_null()) throw QuizRequestError(404, "quiz not found");
    if (!js::equals(js::get(&quiz, "status"), "ready")) throw QuizRequestError(409, "quiz is not ready");
    const Json attempt = validate_attempt(body);
    if (!js::truthy(js::get(&attempt, "ok"))) throw QuizRequestError(400, js::to_string(js::get(&attempt, "reason")));
    const Json score = score_attempt(quiz, attempt["answers"]);
    const Json stored = options_.store->add_attempt(id, attempt["respondent"].get<std::string>(), attempt["answers"], score);
    Json out = Json::object();
    out["attemptId"] = stored["id"];
    out["retake"] = stored["retake"];
    out["quizId"] = id;
    if (const Json* title = js::get(&quiz, "title"); title != nullptr) out["title"] = *title;
    js::spread_into(out, score);
    return out;
}

std::optional<Json> QuizService::call(std::string_view name, const Json& args) {
    const auto arg = [&](std::size_t index) -> const Json* {
        return args.is_array() && index < args.size() ? &args[index] : nullptr;
    };
    const auto id_arg = [&](std::size_t index) { return js::to_string(arg(index)); };
    if (name == "quizService.list") {
        const Json* input = arg(0);
        return list(js::get(input, "kind"), js::get(input, "limit"));
    }
    if (name == "quizService.get") return get(id_arg(0));
    if (name == "quizService.requestDaily") {
        const Json* input = arg(0);
        return request_daily(js::get(input, "date"), js::get(input, "repository"));
    }
    if (name == "quizService.sweepMerged") return sweep_merged();
    if (name == "quizService.retry") return retry(id_arg(0));
    if (name == "quizService.submitAttempt") return submit_attempt(id_arg(0), arg(1));
    return std::nullopt;
}

} // namespace revisor::quiz
