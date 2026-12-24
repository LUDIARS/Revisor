// Domain: native-parity
#include "tools/store_runner.hpp"

#include "cli/context.hpp"
#include "cli/github_access.hpp"
#include "common/js_ops.hpp"
#include "common/js_value.hpp"
#include "store/blobs.hpp"
#include "store/db_port.hpp"
#include "store/handoff_store.hpp"
#include "store/job_store.hpp"
#include "store/retention.hpp"
#include "store/revisor_db.hpp"
#include "store/state_store.hpp"

#include "lapilli/json.hpp"

#include <iostream>
#include <map>
#include <memory>
#include <string>

namespace revisor::tools {
namespace {

using lapilli::Json;
using namespace revisor::store;

Json undefined_marker() {
    Json out = Json::object();
    out["$undefined"] = true;
    return out;
}

Json from_optional(const std::optional<Json>& value) { return value ? *value : undefined_marker(); }

void send(const Json& message) {
    std::cout << lapilli::json::stringify(message) << "\n";
    std::cout.flush();
}

Json ask(const char* what, const std::string& source) {
    Json question = Json::object();
    question["ask"] = what;
    question["source"] = source;
    send(question);
    std::string line;
    if (!std::getline(std::cin, line)) throw std::runtime_error("the harness went away while answering");
    return Json::parse(line).at("value");
}

const Json& arg(const Json& args, std::size_t index) {
    static const Json null_value;
    return index < args.size() ? args[index] : null_value;
}

const Json* opt(const Json& args, std::size_t index, const char* key) {
    if (index >= args.size() || !args[index].is_object()) return nullptr;
    auto it = args[index].find(key);
    return it == args[index].end() ? nullptr : &*it;
}

Params params_of(const Json& list) {
    Params params;
    if (!list.is_array()) return params;
    for (std::size_t i = 0; i < list.size(); ++i) params.push_back(bind_json(&list[i], i + 1));
    return params;
}

Json rows_json(const std::vector<Row>& rows) {
    Json out = Json::array();
    for (const Row& row : rows) out.push_back(row_to_json(row));
    return out;
}

BlobKind blob_kind(const Json& name) {
    if (js::equals(&name, "anatomia")) return BlobKind::anatomia;
    if (js::equals(&name, "review_report")) return BlobKind::review_report;
    js::throw_type_error("Unknown pull request blob kind '" + js::to_string(&name) + "'.");
}

/** A patch template: values { "$current": "field" } read that field of the current record. */
Json fill_patch(const Json& patch, const Json& current) {
    if (!patch.is_object()) return patch;
    Json out = Json::object();
    for (auto it = patch.begin(); it != patch.end(); ++it) {
        const Json& value = it.value();
        if (value.is_object() && value.size() == 1 && value.contains("$current")) {
            const Json* field = js::get(&current, value.at("$current").get<std::string>());
            if (field) out[it.key()] = *field;
        } else {
            out[it.key()] = value;
        }
    }
    return out;
}

struct Handle {
    std::string kind;
    std::unique_ptr<LocalPrStore> pull_requests;
    std::unique_ptr<JobStore> jobs;
    std::unique_ptr<PushHandoffStore> handoffs;
    std::unique_ptr<Db> db;
};

class Runner {
public:
    Json step(const Json& message) {
        const std::string op = message.at("op").get<std::string>();
        if (op == "open") return open(message);
        if (op == "close") {
            close(message.at("handle").get<std::string>());
            return undefined_marker();
        }
        if (op == "call") {
            Handle& handle = find(message.at("handle").get<std::string>());
            return call(handle, nullptr, message.at("method").get<std::string>(), message.value("args", Json::array()));
        }
        if (op == "tx") return transaction(message);
        if (op == "prepareStateForRetention") {
            prepare_state_for_retention(env_, message.at("path").get<std::string>());
            return undefined_marker();
        }
        if (op == "rotateWorkerLog") {
            const auto rotated = rotate_worker_log(message.at("path").get<std::string>(), message.at("nowMs").get<double>(),
                                                   message.value("maxAgeDays", 14.0), message.value("maxBytes", -1.0));
            Json out = Json::object();
            out["rotated"] = rotated.rotated;
            out["reason"] = rotated.reason.empty() ? Json(nullptr) : Json(rotated.reason);
            return out;
        }
        if (op == "workerLogSegmentStart") {
            const auto start = worker_log_segment_start(message.at("path").get<std::string>());
            return start ? js::number(*start) : Json(nullptr);
        }
        throw std::runtime_error("unknown op " + op);
    }

    void close_all() {
        for (auto& [name, handle] : handles_) close_handle(handle);
        handles_.clear();
    }

private:
    Handle& find(const std::string& name) {
        auto it = handles_.find(name);
        if (it == handles_.end()) throw std::runtime_error("unknown handle " + name);
        return it->second;
    }

    static void close_handle(Handle& handle) {
        if (handle.pull_requests) handle.pull_requests->close();
        if (handle.jobs) handle.jobs->close();
        if (handle.handoffs) handle.handoffs->close();
        if (handle.db) handle.db->close();
    }

    void close(const std::string& name) {
        auto it = handles_.find(name);
        if (it == handles_.end()) return;
        Handle handle = std::move(it->second);
        handles_.erase(it);
        close_handle(handle);
    }

    NowFn clock_of(const Json& message) {
        if (!message.contains("clock")) return {};
        const std::string source = message.at("clock").get<std::string>();
        return [source] { return ask("now", source).get<std::string>(); };
    }

    IdFn ids_of(const Json& message) {
        if (!message.contains("ids")) return {};
        const std::string source = message.at("ids").get<std::string>();
        return [source] { return ask("id", source).get<std::string>(); };
    }

    Json open(const Json& message) {
        const std::string name = message.at("handle").get<std::string>();
        const std::string path = message.at("path").get<std::string>();
        Handle handle;
        handle.kind = message.at("kind").get<std::string>();
        if (handle.kind == "pr") {
            LocalPrStoreOptions options;
            options.path = path;
            if (message.contains("legacyPath")) options.legacy_path = message.at("legacyPath").get<std::string>();
            options.now = clock_of(message);
            options.create_id = ids_of(message);
            if (message.value("events", false)) {
                options.on_event = [](const Json& event) {
                    Json line = Json::object();
                    line["event"] = event;
                    send(line);
                };
            }
            handle.pull_requests = std::make_unique<LocalPrStore>(env_, options);
        } else if (handle.kind == "jobs") {
            JobStoreOptions options;
            options.path = path;
            if (message.contains("legacyPath")) options.legacy_path = message.at("legacyPath").get<std::string>();
            options.now = clock_of(message);
            options.create_id = ids_of(message);
            if (message.contains("pid")) {
                const long long pid = message.at("pid").get<long long>();
                options.pid = [pid] { return pid; };
            }
            handle.jobs = std::make_unique<JobStore>(env_, options);
        } else if (handle.kind == "handoff") {
            handle.handoffs = PushHandoffStore::open(path);
        } else if (handle.kind == "db") {
            handle.db = open_revisor_db(path);
        } else {
            throw std::runtime_error("unknown store kind " + handle.kind);
        }
        handles_[name] = std::move(handle);
        return undefined_marker();
    }

    Json transaction(const Json& message) {
        Handle& handle = find(message.at("handle").get<std::string>());
        Db& db = database_of(handle);
        const TransactionMode mode = parse_mode(message.value("mode", std::string("write")));
        return db.transaction(
            [&](Tx& tx) {
                Json results = Json::array();
                for (const Json& step : message.value("steps", Json::array())) {
                    if (step.contains("tx")) {
                        // A transaction opened inside the callback (port misuse).
                        Json nested = step.at("tx");
                        results.push_back(transaction(nested));
                        continue;
                    }
                    const bool outer = step.value("outer", false);
                    results.push_back(call(handle, outer ? nullptr : &tx, step.at("method").get<std::string>(),
                                           step.value("args", Json::array())));
                }
                if (message.contains("throw")) throw js::ThrownError("Error", message.at("throw").get<std::string>());
                return results;
            },
            mode);
    }

    static Db& database_of(Handle& handle) {
        if (handle.db) return *handle.db;
        if (handle.pull_requests) return handle.pull_requests->database();
        if (handle.jobs) return handle.jobs->database();
        if (handle.handoffs) return handle.handoffs->database();
        throw std::runtime_error("no database");
    }

    Json call(Handle& handle, Tx* tx, const std::string& method, const Json& args) {
        if (handle.pull_requests && !tx) return call_pull_requests(*handle.pull_requests, method, args);
        if (handle.jobs && !tx) return call_jobs(*handle.jobs, method, args);
        if (handle.handoffs && !tx) return call_handoffs(*handle.handoffs, method, args);
        Executor& executor = tx ? static_cast<Executor&>(*tx) : static_cast<Executor&>(database_of(handle));
        return call_db(database_of(handle), executor, method, args);
    }

    Json call_db(Db& db, Executor& executor, const std::string& method, const Json& args) {
        if (method == "query") return rows_json(executor.query(arg(args, 0).get<std::string>(), params_of(arg(args, 1))));
        if (method == "exec") {
            Json out = Json::object();
            out["changes"] = executor.exec(arg(args, 0).get<std::string>(), params_of(arg(args, 1))).changes;
            return out;
        }
        if (method == "queryOne") {
            auto row = query_one(executor, arg(args, 0).get<std::string>(), params_of(arg(args, 1)));
            return row ? row_to_json(*row) : Json(nullptr);
        }
        if (method == "getMeta") {
            auto value = get_meta(executor, arg(args, 0).get<std::string>());
            return value ? Json(*value) : Json(nullptr);
        }
        if (method == "setMeta") {
            set_meta(executor, arg(args, 0).get<std::string>(), arg(args, 1).get<std::string>());
            return undefined_marker();
        }
        if (method == "takeCounter") return js::number(take_counter(executor, arg(args, 0).get<std::string>()));
        if (method == "readBlob") return from_optional(read_blob(executor, js::to_string(&arg(args, 0)), blob_kind(arg(args, 1))));
        if (method == "countLegacyBlobs") return count_legacy_blobs(executor);
        if (method == "convertLegacyBlobs") {
            const Json* fixed = opt(args, 0, "nowFixed");
            NowFn now = fixed ? NowFn([value = fixed->get<std::string>()] { return value; })
                              : NowFn([] { return cli::iso_time(cli::now_millis()); });
            const LegacyConversion result = convert_legacy_blobs(db, -1, now);
            Json out = Json::object();
            out["converted"] = result.converted;
            out["remaining"] = result.remaining;
            return out;
        }
        if (method == "planRetention") return plan_retention(db, opt(args, 0, "nowMs")->get<double>());
        if (method == "applyRetention") {
            return apply_retention(db, opt(args, 0, "nowMs")->get<double>(),
                                   [] { return cli::iso_time(cli::now_millis()); });
        }
        throw std::runtime_error("unknown db method " + method);
    }

    static Json call_pull_requests(LocalPrStore& store, const std::string& method, const Json& args) {
        if (method == "ready") {
            store.ready();
            return undefined_marker();
        }
        if (method == "registerRepository") return store.register_repository(arg(args, 0));
        if (method == "updateRepositoryWorkflow") return store.update_repository_workflow(arg(args, 0), arg(args, 1));
        if (method == "updateRepositoryNotify") return store.update_repository_notify(arg(args, 0), arg(args, 1));
        if (method == "getRepository") return store.get_repository(arg(args, 0));
        if (method == "findRepositoryByPath") return store.find_repository_by_path(arg(args, 0));
        if (method == "listRepositories") return store.list_repositories();
        if (method == "createPullRequest") return store.create_pull_request(arg(args, 0));
        if (method == "createPullRequestIfAbsent") {
            const PersistOutcome outcome = store.create_pull_request_if_absent(arg(args, 0));
            Json out = Json::object();
            out["pullRequest"] = outcome.pull_request;
            out["created"] = outcome.created;
            return out;
        }
        if (method == "getPullRequest") return store.get_pull_request(arg(args, 0));
        if (method == "getPullRequestAnatomia") return store.get_pull_request_anatomia(arg(args, 0));
        if (method == "findMergedPullRequestByHead") return store.find_merged_pull_request_by_head(arg(args, 0), arg(args, 1));
        if (method == "findExactPullRequest") return store.find_exact_pull_request(arg(args, 0), arg(args, 1));
        if (method == "listPullRequests") return store.list_pull_requests();
        if (method == "listVersion") return store.list_version();
        if (method == "updatePullRequest") return store.update_pull_request(arg(args, 0), arg(args, 1));
        if (method == "updatePullRequestWith") {
            const Json patch = arg(args, 1);
            return store.update_pull_request_with(arg(args, 0),
                                                  [&patch](Json current) -> std::optional<Json> { return fill_patch(patch, current); });
        }
        if (method == "appendPullRequestEvent") return store.append_pull_request_event(arg(args, 0), arg(args, 1));
        if (method == "updatePushGuard") return store.update_push_guard(arg(args, 0), arg(args, 1));
        if (method == "testWorkflowProducts") return store.test_workflow_products();
        if (method == "readReviewReports") {
            std::vector<std::string> ids;
            for (const Json& id : arg(args, 0)) ids.push_back(id.get<std::string>());
            Json out = Json::array();
            const auto reports = store.read_review_reports(ids);
            // Map entries in the order the ids were asked for, as the Node Map keeps them.
            for (const std::string& id : ids) {
                auto it = reports.find(id);
                if (it != reports.end()) out.push_back(Json::array({id, it->second}));
            }
            return out;
        }
        throw std::runtime_error("unknown LocalPrStore method " + method);
    }

    static Json call_jobs(JobStore& jobs, const std::string& method, const Json& args) {
        if (method == "ready") {
            jobs.ready();
            return undefined_marker();
        }
        if (method == "enqueue") {
            const Json* force = opt(args, 1, "force");
            const EnqueueOutcome outcome = jobs.enqueue(arg(args, 0), force && js::truthy(force));
            Json out = Json::object();
            out["job"] = outcome.job;
            out["created"] = outcome.created;
            return out;
        }
        if (method == "claimNext") return jobs.claim_next(opt(args, 0, "reviewLane"));
        if (method == "promote") return jobs.promote(arg(args, 0));
        if (method == "settle") {
            const Json* status = opt(args, 1, "status");
            const Json* error = opt(args, 1, "error");
            return jobs.settle(arg(args, 0), status ? *status : Json(nullptr), error ? *error : Json(nullptr));
        }
        if (method == "abandonForLocalPr") return jobs.abandon_for_local_pr(&arg(args, 0), &arg(args, 1));
        if (method == "get") return jobs.get(arg(args, 0));
        if (method == "list") return jobs.list();
        if (method == "state") return jobs.state();
        throw std::runtime_error("unknown JobStore method " + method);
    }

    static Json call_handoffs(PushHandoffStore& ledger, const std::string& method, const Json& args) {
        if (method == "find") return ledger.find(arg(args, 0));
        if (method == "create") return ledger.create(arg(args, 0), arg(args, 1), arg(args, 2), arg(args, 3));
        if (method == "transition") {
            ledger.transition(arg(args, 0), arg(args, 1), arg(args, 2), arg(args, 3), arg(args, 4));
            return undefined_marker();
        }
        throw std::runtime_error("unknown PushHandoffStore method " + method);
    }

    cli::Env env_ = cli::Env::current();
    std::map<std::string, Handle> handles_;
};

Json error_json(const char* name, const std::string& message) {
    Json error = Json::object();
    error["name"] = name;
    error["message"] = message;
    Json out = Json::object();
    out["error"] = std::move(error);
    return out;
}

} // namespace

int run_store_protocol() {
    Runner runner;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        Json reply;
        try {
            const Json message = Json::parse(line);
            reply = Json::object();
            reply["result"] = runner.step(message);
        } catch (const js::ThrownError& error) {
            reply = error_json(error.name().c_str(), error.what());
        } catch (const DbPortMisuseError& error) {
            reply = error_json("DbPortMisuseError", error.what());
        } catch (const TransactionLimitError& error) {
            reply = error_json("TransactionLimitError", error.what());
        } catch (const std::exception& error) {
            reply = error_json("Error", error.what());
        }
        send(reply);
    }
    runner.close_all();
    return 0;
}

} // namespace revisor::tools
