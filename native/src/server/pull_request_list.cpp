// Domain: ui-http-boundary
#include "server/request_handler.hpp"

#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/url.hpp"
#include "server/contracts.hpp"
#include "server/json_values.hpp"
#include "server/request_routes.hpp"
#include "server/responses.hpp"

#include <algorithm>
#include <set>
#include <utility>

namespace revisor::server {

using namespace detail;

namespace {

const char* const kListParamsError =
    "view must be full|summary, state must be open|merged|closed|all, and include must be reviewReport.";

const Json* report_version_of(const Json& pull_request) {
    const Json* version = js::get(&pull_request, "reviewReportVersion");
    if (!js::nullish(version)) return version;
    const Json* report = js::get(&pull_request, "reviewReport");
    const Json* nested = js::get(report, "version");
    return js::nullish(nested) ? nullptr : nested;
}

Json full_projection(const Json& pr) {
    Json out = Json::object();
    for (const auto& [key, value] : pr.items())
        if (key != "reviewReport") out[key] = value;
    const Json* version = report_version_of(pr);
    out["reviewReportVersion"] = version == nullptr ? Json(nullptr) : *version;
    return out;
}

const Json* map_get(const Json& map, const Json* key) {
    const Json* entries = js::get(&map, "$map");
    if (!js::is_array(entries)) return nullptr;
    for (const Json& entry : *entries) {
        if (entry.is_array() && entry.size() == 2 && key != nullptr && js::strict_equals(&entry[0], key)) return &entry[1];
    }
    return nullptr;
}

bool keep_state(const Json& pr, const std::string& state) {
    return state == "all" || js::equals(js::get(&pr, "status"), state);
}

const std::set<std::string>& list_states() {
    static const std::set<std::string> states{"open", "merged", "closed", "all"};
    return states;
}

/** parseListIncludes(values): nullopt for an unknown name, else includeReviewReport. */
std::optional<bool> parse_list_includes(const std::vector<std::string>& values) {
    bool review_report = false;
    for (const auto& value : values) {
        std::size_t start = 0;
        while (true) {
            const std::size_t comma = value.find(',', start);
            const std::string name = js::trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (!name.empty()) {
                if (name != "reviewReport") return std::nullopt;
                review_report = true;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    return review_report;
}

} // namespace

Json pull_request_summary(const Json& pr) {
    Json out = Json::object();
    out["id"] = value_or_undefined(pr, "id");
    out["number"] = value_or_undefined(pr, "number");
    out["repository"] = value_or_undefined(pr, "repository");
    out["title"] = value_or_undefined(pr, "title");
    out["status"] = value_or_undefined(pr, "status");
    out["checkStatus"] = value_or_undefined(pr, "checkStatus");
    out["reviewLane"] = value_or_null(pr, "reviewLane");
    out["headSha"] = value_or_undefined(pr, "headSha");
    const Json* version = report_version_of(pr);
    out["reviewReportVersion"] = version == nullptr ? Json(nullptr) : *version;
    out["mergeCommitSha"] = value_or_null(pr, "mergeCommitSha");
    out["externalVerification"] = value_or_null(pr, "externalVerification");
    out["createdAt"] = value_or_undefined(pr, "createdAt");
    out["updatedAt"] = value_or_undefined(pr, "updatedAt");
    out["decision"] = value_or_undefined(pr, "decision");
    return out;
}

Json deferred_publications(const Json* pull_requests) {
    Json out = Json::array();
    if (pull_requests == nullptr) return out;
    if (!pull_requests->is_array()) js::throw_type_error("pullRequests.filter is not a function");
    const auto field = [](const Json& pr, const char* key) {
        const Json* value = js::get(&pr, key);
        return js::nullish(value) ? Json(nullptr) : *value;
    };
    for (const Json& pr : *pull_requests) {
        if (!pr.is_object() || !js::equals(js::get(&pr, "publication"), "deferred")) continue;
        Json item = Json::object();
        const Json* repository = js::get(&pr, "repository");
        item["repository"] = repository == nullptr ? undefined_value() : *repository;
        item["number"] = field(pr, "number");
        const Json* title = js::get(&pr, "title");
        item["title"] = js::nullish(title) ? Json("") : *title;
        item["mergeCommitSha"] = field(pr, "mergeCommitSha");
        item["reason"] = field(pr, "deferredPublishReason");
        item["mergedAt"] = field(pr, "mergedAt");
        out.push_back(std::move(item));
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        const Json& left = a["mergedAt"];
        const Json& right = b["mergedAt"];
        if (left.is_null()) return false;
        if (right.is_null()) return true;
        return js::to_string(&left) < js::to_string(&right);
    });
    return out;
}

std::string list_response_body(const Json& pull_requests, const std::string& view, const std::string& state,
                               bool include_review_report, const Json& reports) {
    Json projected = Json::array();
    for (const Json& pr : pull_requests) {
        if (!keep_state(pr, state)) continue;
        if (view == "summary") {
            projected.push_back(pull_request_summary(pr));
        } else if (include_review_report) {
            const Json* stored = map_get(reports, js::get(&pr, "id"));
            const Json* report = js::nullish(stored) ? js::get(&pr, "reviewReport") : stored;
            // `{ ...rest, reviewReport }` keeps reviewReport where the record had it.
            Json out = Json::object();
            for (const auto& [key, value] : pr.items()) {
                if (key == "reviewReportVersion") continue;
                if (key == "reviewReport") {
                    if (report != nullptr) out["reviewReport"] = *report;
                    continue;
                }
                out[key] = value;
            }
            if (report != nullptr && !out.contains("reviewReport")) out["reviewReport"] = *report;
            projected.push_back(std::move(out));
        } else {
            projected.push_back(full_projection(pr));
        }
    }
    Json body = Json::object();
    body["pullRequests"] = std::move(projected);
    prune(body);
    return lapilli::json::stringify(body);
}

std::string ListResponseCache::render(const std::string& source, const std::string& key,
                                      const std::function<std::string()>& build) {
    std::lock_guard lock(mutex_);
    if (source.empty() || source != source_) {
        bodies_.clear();
        source_ = source;
    }
    if (auto it = bodies_.find(key); it != bodies_.end()) return it->second;
    std::string body = build();
    if (!source.empty()) bodies_[key] = body;
    return body;
}

HttpResponse RequestRouter::list_response(ListResponseCache& cache, const std::string& search) {
    const auto query = query_of(search);
    const std::string view = lapilli::url::query_get(query, "view").value_or("full");
    const std::string state = lapilli::url::query_get(query, "state").value_or("all");
    const auto includes = parse_list_includes(lapilli::url::query_get_all(query, "include"));
    if ((view != "full" && view != "summary") || !list_states().count(state) || !includes) {
        return error_json(400, kListParamsError);
    }
    const bool include_review_report = *includes;
    std::string identity;
    const Json pull_requests = call("localPrService.listPullRequests", Json::array(), &identity);
    const std::string key = view + "|" + state + "|" + (include_review_report ? "reviewReport" : "");
    return send_serialized_json(200, cache.render(identity, key, [&] {
        if (!pull_requests.is_array()) js::throw_type_error("pullRequests.filter is not a function");
        Json reports = Json::object();
        if (include_review_report && view != "summary") {
            Json ids = Json::array();
            for (const Json& pr : pull_requests)
                if (keep_state(pr, state)) ids.push_back(value_or_null(pr, "id"));
            Json read = services_.has("localPrService.readReviewReports")
                ? call("localPrService.readReviewReports", args_of({ids}))
                : undefined_value();
            if (!read.is_discarded() && !read.is_null()) reports = std::move(read);
        }
        return list_response_body(pull_requests, view, state, include_review_report, reports);
    }));
}

} // namespace revisor::server
