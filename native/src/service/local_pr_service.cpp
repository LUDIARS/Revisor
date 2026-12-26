// Domain: local-pr-lifecycle
#include "service/local_pr_service.hpp"

#include "cli/git.hpp"
#include "common/failure_code.hpp"
#include "common/js_date.hpp"
#include "common/js_json.hpp"
#include "common/js_ops.hpp"
#include "common/js_string.hpp"
#include "common/js_value.hpp"
#include "lapilli/fs.hpp"
#include "logic/local_contracts.hpp"
#include "merge/release_publisher.hpp"
#include "service/local_pr_values.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <filesystem>
#include <set>

namespace revisor::service {

using namespace detail;

namespace {

/** String#trimEnd. */
std::string trim_end(const std::string& utf8) {
    std::size_t end = 0;
    std::size_t index = 0;
    while (index < utf8.size()) {
        const auto lead = static_cast<unsigned char>(utf8[index]);
        std::size_t length = 1;
        char32_t cp = lead;
        if (lead >= 0xF0) length = 4, cp = lead & 0x07;
        else if (lead >= 0xE0) length = 3, cp = lead & 0x0F;
        else if (lead >= 0xC0) length = 2, cp = lead & 0x1F;
        for (std::size_t k = 1; k < length && index + k < utf8.size(); ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(utf8[index + k]) & 0x3F);
        }
        index += length;
        if (!js::is_js_space(cp)) end = std::min(index, utf8.size());
    }
    return utf8.substr(0, end);
}

/** comparablePath: realpath, forward slashes, no trailing slash, lower case. */
std::string comparable_path(const std::string& path) {
    std::error_code code;
    const auto real = std::filesystem::canonical(lapilli::fs::from_utf8(path), code);
    if (code) fail("ENOENT: no such file or directory, realpath '" + path + "'");
    std::string text = lapilli::fs::to_utf8(real);
    std::replace(text.begin(), text.end(), '\\', '/');
    while (!text.empty() && text.back() == '/') text.pop_back();
    return js::to_lower_case(text);
}

} // namespace

Json append_source_links(const Json& body, const Json* source_links) {
    if (!js::is_array(source_links) || source_links->empty()) return body;
    std::string section = "関連メッセージ:";
    for (const Json& link : *source_links) {
        std::string label;
        for (const char ch : text(get(link, "label"))) {
            if (ch == '\\' || ch == '[' || ch == ']') label += '\\';
            label += ch;
        }
        section += "\n- [" + label + "](<" + text(get(link, "url")) + ">)";
    }
    if (js::truthy(&body)) return trim_end(text(&body)) + "\n\n" + section;
    return section;
}

LocalPrService::LocalPrService(LocalPrServiceOptions options) : options_(std::move(options)) {
    if (options_.store == nullptr || !options_.queue.submit) {
        js::throw_type_error("Local PR service requires a state store and review queue.");
    }
    if (!options_.activity) options_.activity = std::make_shared<MergeActivity>();
    if (!options_.now) options_.now = js::iso_now;
    if (!options_.write_stderr) options_.write_stderr = [](const std::string&) {};
    if (!options_.store->path().empty()) lifecycle_lock_path_ = options_.store->path() + ".lifecycle";
}

std::string LocalPrService::now() { return options_.now(); }

void LocalPrService::log(const std::string& event, const Json& detail, const std::string& level) {
    if (options_.log) options_.log(event, detail, level);
}

worker::ReporterStore LocalPrService::reporter_store() {
    store::LocalPrStore& state = *options_.store;
    worker::ReporterStore store;
    store.get_pull_request = [&state](const Json& id) { return state.get_pull_request(id); };
    store.update_pull_request = [&state](const Json& id, const Json& patch) {
        state.update_pull_request(id, patch.is_discarded() ? std::nullopt : std::optional<Json>(patch));
    };
    store.update_pull_request_with = [&state](const Json& id, const std::function<Json(const Json&)>& create) {
        return state.update_pull_request_with(id, [&create](Json current) -> std::optional<Json> {
            Json patch = create(current);
            if (patch.is_discarded()) return std::nullopt;
            return patch;
        });
    };
    store.append_pull_request_event = [&state](const Json& id, const Json& event) {
        state.append_pull_request_event(id, event);
    };
    store.path = state.path();
    return store;
}

// ---- repositories ----

Json LocalPrService::register_repository(const Json& registration) {
    const std::string root_path = text(get(registration, "rootPath"));
    std::error_code code;
    if (!std::filesystem::exists(lapilli::fs::from_utf8(root_path), code)) {
        fail("ENOENT: no such file or directory, access '" + root_path + "'");
    }
    const std::string top_level = cli::git(root_path, {"rev-parse", "--show-toplevel"});
    if (comparable_path(top_level) != comparable_path(root_path)) {
        fail("root_path must be the root of a Git working tree.", failure_code::invalid_argument);
    }
    cli::git(root_path, {"rev-parse", "--verify", "refs/heads/" + text(get(registration, "baseRef"))});
    options_.prepare_version_file(root_path);
    const GuardOptions guard{root_path, options_.cli_path, options_.store->path()};
    const std::string hook_path = options_.guard_needs_install(guard)
        ? options_.install_guard(guard)
        : cli::git(root_path, {"rev-parse", "--git-path", "hooks/pre-push"});
    Json record = js::spread_copy(registration);
    record["hookPath"] = hook_path;
    return options_.store->register_repository(record);
}

Json LocalPrService::update_repository_notify(const Json& repository, const Json& notify) {
    if (missing(options_.store->get_repository(repository))) return nullptr;
    return options_.store->update_repository_notify(repository, logic::repository_notify(&notify));
}

// ---- submission ----

Json LocalPrService::reuse_submitted_pull_request(const Json& existing, const Json& submission,
                                                  const Json& repository) {
    const auto submission_patch = [&submission](const Json& current) -> std::optional<Json> {
        if (!in_flight(current)) return std::nullopt;
        Json patch = Json::object();
        if (js::truthy(get(submission, "sessionId")) && !js::truthy(get(current, "sessionId"))) {
            patch["sessionId"] = *get(submission, "sessionId");
        }
        const Json current_links = coalesce(get(current, "sourceLinks"), Json::array());
        std::set<std::string> known;
        for (const Json& link : current_links) {
            const Json* url = get(link, "url");
            known.insert(url == nullptr ? std::string("\x01undefined") : url->dump());
        }
        Json added = Json::array();
        const Json submitted_links = coalesce(get(submission, "sourceLinks"), Json::array());
        for (const Json& link : submitted_links) {
            const Json* url = get(link, "url");
            if (known.count(url == nullptr ? std::string("\x01undefined") : url->dump()) == 0) added.push_back(link);
        }
        if (!added.empty()) {
            Json links = current_links;
            for (const Json& link : added) links.push_back(link);
            patch["sourceLinks"] = std::move(links);
            const Json* body = get(current, "body");
            patch["body"] = append_source_links(body == nullptr ? Json(undefined()) : *body, &added);
        }
        return patch;
    };
    const Json reused = options_.store->update_pull_request_with(get(existing, "id") ? *get(existing, "id") : Json(),
                                                                 [&](Json current) { return submission_patch(current); });
    const Json repaired = in_flight(reused) && !js::truthy(get(reused, "jobId"))
        ? enqueue(repository, reused, false, true, Json::object())
        : reused;
    if (js::equals(get(submission, "reviewLane"), "fast") && normalize_review_lane(get(repaired, "reviewLane")) != "fast") {
        Json promotion = Json::object();
        promotion["sessionId"] = coalesce(get(submission, "sessionId"), nullptr);
        return promote_pull_request(*get(repaired, "id"), promotion);
    }
    return repaired;
}

namespace {

/** Gives a failure of `work` that has no code yet this one. */
template <std::invocable Work>
void with_code(const char* code, Work work) {
    try {
        work();
    } catch (const worker::WorkspaceError& error) {
        if (!error.code().empty()) throw;
        throw worker::WorkspaceError(error.what(), error.exit_code(), error.name(), code);
    }
}

} // namespace

Json LocalPrService::submit_pull_request(const Json& submission) {
    if (js::equals(get(submission, "reviewLane"), "fast")) assert_fast_lane_available();
    const Json repository = options_.store->get_repository(coalesce(get(submission, "repository"), undefined()));
    if (missing(repository)) fail("Repository '" + text(get(submission, "repository")) + "' is not registered.", failure_code::repository_not_found);
    const Json base_ref = coalesce(get(submission, "baseRef"), coalesce(get(repository, "baseRef"), undefined()));
    if (!js::strict_equals(&base_ref, get(repository, "baseRef"))) {
        fail("Local PR base_ref must match the registered base '" + text(get(repository, "baseRef")) + "'.", failure_code::base_mismatch);
    }
    const std::string root_path = text(get(repository, "rootPath"));
    Json refs;
    with_code(failure_code::head_not_found, [&] {
        refs = worker::inspect_local_pull_request(root_path, text(get(submission, "headRef")), text(&base_ref));
    });
    with_code(failure_code::version_changed, [&] {
        merge::assert_local_version_unchanged(root_path, text(get(refs, "baseSha")), text(get(refs, "headSha")));
    });
    const Json existing = options_.store->find_exact_pull_request(*get(repository, "repository"), *get(refs, "headSha"));
    if (!missing(existing)) return reuse_submitted_pull_request(existing, submission, repository);
    const Json merged = options_.store->find_merged_pull_request_by_head(*get(repository, "repository"), *get(refs, "headSha"));
    if (!missing(merged)) return merged;

    Json candidate = Json::object();
    put(candidate, "repository", get(repository, "repository"));
    put(candidate, "title", get(submission, "title"));
    const Json* body = get(submission, "body");
    const Json appended = append_source_links(body == nullptr ? Json(undefined()) : *body, get(submission, "sourceLinks"));
    if (!appended.is_discarded()) candidate["body"] = appended;
    candidate["sourceLinks"] = coalesce(get(submission, "sourceLinks"), Json::array());
    put(candidate, "author", get(submission, "author"));
    candidate["draft"] = false;
    candidate["labels"] = coalesce(get(submission, "labels"), Json::array());
    candidate["assignees"] = coalesce(get(submission, "assignees"), Json::array());
    candidate["reviewers"] = coalesce(get(submission, "reviewers"), Json::array());
    put(candidate, "headRef", get(submission, "headRef"));
    candidate["baseRef"] = base_ref;
    put(candidate, "headSha", get(refs, "headSha"));
    put(candidate, "baseSha", get(refs, "baseSha"));
    candidate["sessionId"] = coalesce(get(submission, "sessionId"), nullptr);
    candidate["reviewLane"] = normalize_review_lane(get(submission, "reviewLane"));
    const store::PersistOutcome creation = options_.store->create_pull_request_if_absent(candidate);
    if (!creation.created) return reuse_submitted_pull_request(creation.pull_request, submission, repository);
    const Json& pull_request = creation.pull_request;
    announce_lifecycle("created", pull_request);
    if (options_.defer_preparation) {
        Json first_review = Json::object();
        first_review["probeConflict"] = true;
        return enqueue(repository, pull_request, false, true, first_review);
    }
    const Json probe = probe_base_mergeability(repository, pull_request);
    if (js::equals(get(probe, "status"), "conflict")) {
        Json patch = Json::object();
        patch["checkStatus"] = "action_required";
        patch["reasons"] = array_of({coalesce(get(probe, "reason"), nullptr)});
        return options_.store->update_pull_request(*get(pull_request, "id"), patch);
    }
    return enqueue(repository, pull_request, false, true, Json::object());
}

Json LocalPrService::probe_base_mergeability(const Json& repository, const Json& pull_request) const {
    if (!options_.probe_mergeability) return nullptr;
    try {
        const Json merge_repository = options_.prepare_merge(repository, pull_request, options_.store->path());
        return options_.probe_mergeability(merge_repository, coalesce(get(pull_request, "baseRef"), undefined()),
                                           coalesce(get(pull_request, "headSha"), undefined()));
    } catch (const std::exception&) {
        return nullptr;
    }
}

} // namespace revisor::service
