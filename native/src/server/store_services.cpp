// Domain: local-pr-lifecycle
#include "server/store_services.hpp"

#include "cli/config_store.hpp"
#include "cli/file_lock.hpp"
#include "cli/push_guard.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "logic/local_contracts.hpp"
#include "logic/pr_disposition.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/json.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace revisor::server {
namespace {

constexpr double kMaximumScore = 50;
constexpr double kMinimumMaximumComplexity = 20;
constexpr double kMinimumProjectOrphans = 5;

bool is_integer(const Json* value) {
    if (value == nullptr || !value->is_number()) return false;
    const double number = value->get<double>();
    return std::isfinite(number) && std::trunc(number) == number;
}

bool is_finite_number(const Json* value) {
    return value != nullptr && value->is_number() && std::isfinite(value->get<double>());
}

bool is_safe_integer(const Json* value) {
    return is_integer(value) && std::fabs(value->get<double>()) <= 9007199254740991.0;
}

/** measuredFunctionComplexities(quality): the per-function values, or nullopt. */
std::optional<std::vector<double>> measured_function_complexities(const Json* quality) {
    const Json* snapshot = js::get(quality, "functionComplexity");
    const Json* expected = js::get(js::get(quality, "complexity"), "functions");
    const Json* version = js::get(snapshot, "version");
    const Json* metric = js::get(snapshot, "metric");
    const Json* functions = js::get(snapshot, "functions");
    if (version == nullptr || !version->is_number() || version->get<double>() != 1) return std::nullopt;
    if (!js::equals(metric, "call-out-degree-plus-one") || !js::is_array(functions)) return std::nullopt;
    if (!is_integer(expected) || expected->get<double>() <= 0) return std::nullopt;
    if (static_cast<double>(functions->size()) != expected->get<double>()) return std::nullopt;
    std::vector<double> values;
    for (const Json& entry : *functions) {
        const Json* value = js::get(&entry, "value");
        if (!is_integer(value) || value->get<double>() < 1) return std::nullopt;
        values.push_back(value->get<double>());
    }
    return values;
}

/** completedReview(pr). */
bool completed_review(const Json& pr) {
    if (js::equals(js::get(&pr, "status"), "closed")) return false;
    const Json* reviewed = js::get(&pr, "reviewedHeadSha");
    if (!js::truthy(reviewed)) return false;
    const Json* head = js::get(&pr, "headSha");
    const std::string reviewed_lower = js::to_lower_case(js::to_string(reviewed));
    if (js::nullish(head) || reviewed_lower != js::to_lower_case(js::to_string(head))) return false;
    return js::equals(js::get(&pr, "checkStatus"), "test_ok") || js::equals(js::get(&pr, "checkStatus"), "action_required");
}

/** newestFirst(left, right) as a sort comparator value. */
double newest_first(const Json& left, const Json& right) {
    const int order = js::locale_compare(js::to_string(js::get(&right, "createdAt")),
                                         js::to_string(js::get(&left, "createdAt")));
    if (order != 0) return order;
    return js::to_number(js::get(&right, "number")) - js::to_number(js::get(&left, "number"));
}

Json thresholds() {
    Json value = Json::object();
    value["maximumScore"] = 50;
    value["minimumMaximumComplexity"] = 20;
    value["minimumProjectOrphans"] = 5;
    return value;
}

Json not_found_error() {
    ServiceError error("Error", "Local PR was not found.");
    error.status = 404;
    Json inner = Json::object();
    inner["code"] = "not_found";
    inner["message"] = "Local PR was not found.";
    Json body = Json::object();
    body["error"] = std::move(inner);
    error.body = std::move(body);
    throw error;
}

const Json& arg(const Json& args, std::size_t index) {
    static const Json missing = undefined_value();
    return args.is_array() && index < args.size() ? args[index] : missing;
}

/** A store null (no record) is null to the handler, as the Node stores return it. */
Json nullable(Json value) { return value.is_discarded() ? Json(nullptr) : value; }

[[noreturn]] void not_ported(std::string_view name) {
    throw ServiceError("Error", std::string(name) + " is not available in the native server yet.");
}

} // namespace

Json refactoring_proposal(const Json* pull_request) {
    const Json* quality = js::get(js::get(pull_request, "anatomia"), "quality");
    const Json* complexity = js::get(quality, "complexity");
    const auto functions = measured_function_complexities(quality);
    const Json* score = js::get(complexity, "score");
    const bool measured = functions.has_value() && is_finite_number(score);
    Json findings = Json::array();
    if (measured && score->get<double>() <= kMaximumScore) {
        findings.push_back("集計複雑度スコア " + js::number_to_string(score->get<double>()) + " / 100 (提案: 50 以下)");
    }
    if (functions) {
        double maximum = 0;
        for (const double value : *functions) maximum = std::max(maximum, value);
        if (maximum >= kMinimumMaximumComplexity) {
            findings.push_back("関数の最大複雑度 " + js::number_to_string(maximum)
                               + " (呼び出し出次数 + 1、提案: 20 以上)");
        }
    }
    const Json* orphans = js::get(quality, "projectOrphans");
    const Json* count = js::get(orphans, "count");
    const bool orphans_measured = js::equals(js::get(orphans, "status"), "measured")
        && js::equals(js::get(orphans, "scope"), "project") && is_safe_integer(count) && count->get<double>() >= 0;
    if (orphans_measured && count->get<double>() >= kMinimumProjectOrphans) {
        findings.push_back("プロジェクト全体の孤立関数 " + js::number_to_string(count->get<double>())
                           + " 件 (提案: 5 件以上)");
    }
    Json proposal = Json::object();
    proposal["status"] = !findings.empty() ? "suggested" : measured && orphans_measured ? "clear" : "unmeasured";
    proposal["advisory"] = true;
    proposal["findings"] = std::move(findings);
    proposal["projectOrphanCount"] = orphans_measured ? *count : Json(nullptr);
    proposal["projectOrphanStatus"] = orphans_measured ? "measured" : "unmeasured";
    const Json* number = js::get(pull_request, "number");
    proposal["sourcePrNumber"] = js::nullish(number) ? Json(nullptr) : *number;
    const Json* head = js::get(pull_request, "reviewedHeadSha");
    proposal["sourceHeadSha"] = js::nullish(head) ? Json(nullptr) : *head;
    proposal["thresholds"] = thresholds();
    return proposal;
}

Json project_refactoring_proposals(const Json& repositories, const Json& pull_requests,
                                   const std::function<Json(const Json&)>& proposal_of) {
    std::vector<std::pair<std::string, std::vector<const Json*>>> candidates;
    std::map<std::string, std::size_t> index;
    if (pull_requests.is_array()) {
        for (const Json& pr : pull_requests) {
            if (!completed_review(pr)) continue;
            const std::string key = js::to_lower_case(js::to_string(js::get(&pr, "repository")));
            auto [found, inserted] = index.emplace(key, candidates.size());
            if (inserted) candidates.push_back({key, {}});
            candidates[found->second].second.push_back(&pr);
        }
    }
    std::map<std::string, Json> latest;
    for (auto& [key, reviews] : candidates) {
        std::stable_sort(reviews.begin(), reviews.end(),
                         [](const Json* left, const Json* right) { return newest_first(*left, *right) < 0; });
        for (const Json* pr : reviews) {
            Json proposal = proposal_of(*pr);
            if (js::equals(js::get(&proposal, "status"), "unmeasured")) continue;
            latest[key] = std::move(proposal);
            break;
        }
    }
    Json projected = Json::array();
    if (!repositories.is_array()) return projected;
    for (const Json& repository : repositories) {
        Json entry = js::spread_copy(repository);
        const auto found = latest.find(js::to_lower_case(js::to_string(js::get(&repository, "repository"))));
        entry["refactoringProposal"] = found != latest.end() ? found->second : refactoring_proposal(nullptr);
        projected.push_back(std::move(entry));
    }
    return projected;
}

std::string decision_settings_key(const Json& settings) {
    const auto pick = [&](std::string_view key, Json fallback) {
        const Json* value = js::get(&settings, key);
        return js::nullish(value) ? fallback : *value;
    };
    Json key = Json::array();
    key.push_back(pick("autoMergeEnabled", false));
    key.push_back(pick("autoMergeRiskThreshold", nullptr));
    key.push_back(pick("autoMergeRequiresRuntimeVerificationClear", nullptr));
    return lapilli::json::stringify(key);
}

StoreServices::StoreServices(store::LocalPrStore& store, store::JobStore& jobs, StoreServicesOptions options)
    : store_(store), jobs_(jobs), options_(std::move(options)) {
    if (!options_.load_settings) {
        options_.load_settings = [env = options_.env] { return cli::config::read_settings(env); };
    }
    if (!options_.now) options_.now = [] { return js::iso_now(); };
}

StoreServices::~StoreServices() {
    if (ledger_) ledger_->close();
}

bool StoreServices::has(std::string_view name) {
    for (const std::string& member : options_.extra_members)
        if (member == name) return true;
    // createRequestHandler's optional members, as `startRevisor` passes them.
    return name == "localPrService.store" || name == "localPrService.store.listRepositories"
        || name == "localPrService.getRepository" || name == "localPrService.readReviewReports"
        || name == "reviewWorkers" || name == "reviewWorkers.progress";
}

namespace {

ServiceError service_error(const js::ThrownError& error) {
    ServiceError out(error.name(), error.what());
    out.code = error.code();
    return out;
}

} // namespace

Json StoreServices::call(std::string_view name, const Json& args, std::string* identity) {
    if (identity != nullptr) identity->clear();
    if (options_.write_calls) {
        try {
            if (std::optional<Json> written = options_.write_calls(name, args)) return std::move(*written);
        } catch (const ServiceError&) {
            throw;
        } catch (const js::ThrownError& error) {
            throw service_error(error);
        } catch (const std::exception& error) {
            throw ServiceError("Error", error.what());
        }
    }
    std::lock_guard lock(mutex_);
    try {
        return dispatch(name, args, identity);
    } catch (const ServiceError&) {
        throw;
    } catch (const js::ThrownError& error) {
        throw service_error(error);
    } catch (const std::exception& error) {
        throw ServiceError("Error", error.what());
    }
}

Json StoreServices::dispatch(std::string_view name, const Json& args, std::string* identity) {
    if (name == "localPrService.listPullRequests") return list_pull_requests(identity);
    if (name == "localPrService.listRepositories") return list_repositories();
    if (name == "localPrService.getPullRequest") {
        const Json pull_request = nullable(store_.get_pull_request(arg(args, 0)));
        if (pull_request.is_null()) return nullptr;
        const Json settings = options_.load_settings();
        return logic::decide_pull_request(pull_request, &settings);
    }
    if (name == "localPrService.getRepository" || name == "localPrService.store.getRepository") {
        return nullable(store_.get_repository(arg(args, 0)));
    }
    if (name == "localPrService.testWorkflowProducts") return store_.test_workflow_products();
    if (name == "localPrService.readReviewReports") {
        std::vector<std::string> ids;
        if (arg(args, 0).is_array()) {
            for (const Json& id : arg(args, 0)) ids.push_back(js::to_string(&id));
        }
        Json entries = Json::array();
        for (auto& [id, report] : store_.read_review_reports(ids)) entries.push_back(Json::array({id, report}));
        Json map = Json::object();
        map["$map"] = std::move(entries);
        return map;
    }
    if (name == "localPrService.recordExternalVerification") {
        return record_external_verification(arg(args, 0), arg(args, 1));
    }
    if (name == "localPrService.updateRepositoryNotify") {
        const Json existing = nullable(store_.get_repository(arg(args, 0)));
        if (!js::truthy(&existing)) return nullptr;
        const Json& notify = arg(args, 1);
        return store_.update_repository_notify(arg(args, 0),
                                               logic::repository_notify(notify.is_discarded() ? nullptr : &notify));
    }
    if (name == "localPrService.store.listRepositories") return store_.list_repositories();
    if (name == "localPrService.store.listPullRequests") return store_.list_pull_requests();
    if (name == "localPrService.store.getPullRequest") return nullable(store_.get_pull_request(arg(args, 0)));
    if (name == "localPrService.store.updatePullRequest") {
        const Json& patch = arg(args, 1);
        return store_.update_pull_request(arg(args, 0), patch.is_discarded() ? std::nullopt : std::optional<Json>(patch));
    }
    if (name == "localPrService.store.updateRepositoryWorkflow") {
        return store_.update_repository_workflow(arg(args, 0), arg(args, 1));
    }
    if (name == "localPrService.store.updatePushGuard") return store_.update_push_guard(arg(args, 0), arg(args, 1));
    if (name == "queue.state") return jobs_.state();
    if (name == "reviewWorkers.state") return review_work_state();
    if (name == "reviewWorkers.progress") return Json::object();
    if (name == "pushHandoffLedger") {
        ledger();
        return undefined_value();
    }
    if (name == "pushHandoffLedger.find") return nullable(ledger().find(arg(args, 0)));
    if (name == "pushHandoffLedger.create") {
        return ledger().create(arg(args, 0), arg(args, 1), arg(args, 2), arg(args, 3));
    }
    if (name == "pushHandoffLedger.transition") {
        ledger().transition(arg(args, 0), arg(args, 1), arg(args, 2), arg(args, 3), arg(args, 4));
        return undefined_value();
    }
    not_ported(name);
}

const Json& StoreServices::list_pull_requests(std::string* identity) {
    const Json settings = options_.load_settings();
    // Read the version before records so a concurrent write cannot pair a fresh token with old data.
    const Json version = store_.list_version();
    const std::string key = decision_settings_key(settings);
    if (!version.is_null() && decided_.filled && version == decided_.version && key == decided_.settings_key) {
        if (identity != nullptr) *identity = "decided:" + lapilli::json::stringify(version) + "|" + key;
        return decided_.value;
    }
    // A store without a version is read again every time.
    decided_ = {version, key, logic::decide_pull_requests(store_.list_pull_requests(), &settings), !version.is_null()};
    if (decided_.filled && identity != nullptr) *identity = "decided:" + lapilli::json::stringify(version) + "|" + key;
    return decided_.value;
}

void StoreServices::read_pull_requests(const std::function<void(const Json& pull_requests)>& reader) {
    std::lock_guard lock(mutex_);
    reader(list_pull_requests(nullptr));
}

Json StoreServices::list_version() {
    std::lock_guard lock(mutex_);
    return store_.list_version();
}

Json StoreServices::stored_pull_requests() {
    const Json version = store_.list_version();
    if (!version.is_null() && stored_.filled && version == stored_.version) return stored_.value;
    Json value = store_.list_pull_requests();
    if (!version.is_null()) stored_ = {version, std::string(), value, true};
    return value;
}

Json StoreServices::list_repositories() {
    const Json repositories = store_.list_repositories();
    const Json pull_requests = stored_pull_requests();
    std::map<std::string, Json> referenced;
    Json projected = project_refactoring_proposals(repositories, pull_requests, [&](const Json& pr) {
        const std::string key = js::to_string(js::get(&pr, "id")) + std::string(1, '\0')
            + js::to_string(js::get(&pr, "updatedAt"));
        auto found = proposals_.find(key);
        Json proposal;
        if (found != proposals_.end()) {
            proposal = found->second;
        } else {
            Json copy = js::spread_copy(pr);
            const Json* anatomia = js::get(&pr, "anatomia");
            copy["anatomia"] = js::nullish(anatomia) ? nullable(store_.get_pull_request_anatomia(pr.at("id"))) : *anatomia;
            proposal = refactoring_proposal(&copy);
        }
        referenced[key] = proposal;
        return proposal;
    });
    proposals_ = std::move(referenced);
    return projected;
}

Json StoreServices::record_external_verification(const Json& id, const Json& verification) {
    const Json current = nullable(store_.get_pull_request(id));
    if (!js::truthy(&current)) not_found_error();
    const std::string now = options_.now();
    const Json recorded = store_.update_pull_request_with(id, [&](Json record) -> std::optional<Json> {
        if (!js::equals(js::get(&record, "status"), "open")) {
            ServiceError error("Error", "External verification can only be recorded for an open local PR.");
            error.status = 409;
            Json body = Json::object();
            body["error"] = error.what();
            const Json* status = js::get(&record, "status");
            body["status"] = status == nullptr ? undefined_value() : *status;
            strip_undefined(body);
            error.body = std::move(body);
            throw error;
        }
        const Json* head = js::get(&record, "headSha");
        const Json* supplied = js::get(&verification, "headSha");
        if (!js::strict_equals(supplied, head)) {
            ServiceError error("Error", "External verification head SHA does not match the local PR.");
            error.status = 409;
            Json body = Json::object();
            body["error"] = error.what();
            body["headSha"] = head == nullptr ? undefined_value() : *head;
            strip_undefined(body);
            error.body = std::move(body);
            throw error;
        }
        Json external = js::spread_copy(verification);
        external["recordedAt"] = now;
        Json patch = Json::object();
        patch["externalVerification"] = std::move(external);
        return patch;
    });
    const Json settings = options_.load_settings();
    return logic::decide_pull_request(recorded, &settings);
}

Json StoreServices::review_work_state() {
    // readWorkerState: the worker's presence lock is the proof of life, the file only its report.
    Json empty = Json::object();
    empty["queues"] = Json::array();
    const std::string jobs_path = jobs_.path();
    if (!cli::is_lock_held(jobs_path + ".worker")) return empty;
    std::ifstream file(lapilli::fs::from_utf8(jobs_path + ".workers.json"), std::ios::binary);
    if (!file) return empty;
    std::stringstream text;
    text << file.rdbuf();
    try {
        const Json parsed = js::parse_json(text.str());
        const Json* queues = js::get(&parsed, "queues");
        if (!js::is_array(queues)) return empty;
        Json state = Json::object();
        state["queues"] = *queues;
        return state;
    } catch (...) {
        return empty;
    }
}

store::PushHandoffStore& StoreServices::ledger() {
    if (!ledger_) ledger_ = store::PushHandoffStore::open(store_.path());
    return *ledger_;
}

} // namespace revisor::server
