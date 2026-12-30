// Domain: remote-publication
#include "merge/publication_records.hpp"

#include "cli/file_lock.hpp"
#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "logic/leakage.hpp"
#include "worker/workspace.hpp"

#include "lapilli/crypto.hpp"

#include <algorithm>

namespace revisor::merge {

namespace {

constexpr std::size_t kMaxBoardMessageLength = 2'000;
constexpr std::size_t kMaxLogDetailLength = 16'000;
constexpr const char* kPendingPublishNamespace = "refs/revisor/pending-publish";

/** truncateEnd(text, maximumLength) in UTF-16 units. */
std::string truncate_end(const std::string& text, std::size_t maximum) {
    const std::wstring units = js::to_units(text);
    if (units.size() <= maximum) return text;
    return "[truncated " + std::to_string(units.size() - maximum) + " chars]\n"
           + js::from_units(std::wstring_view(units).substr(units.size() - maximum));
}

std::string error_text(const FailureText& error, bool include_stack) {
    if (!error.is_error) return error.message;
    return include_stack && error.stack && !error.stack->empty() ? *error.stack : error.message;
}

const Json* field(const Json* object, std::string_view key) {
    return js::get(object, key);
}

} // namespace

bool is_deferred_publication(const Json* publication) {
    return publication != nullptr && publication->is_object()
           && js::equals(js::get(publication, "publication"), kPublicationDeferred);
}

std::string pending_publish_ref(const Json& local_pr_id) {
    return std::string(kPendingPublishNamespace) + "/" + lapilli::crypto::sha256_hex(js::to_string(&local_pr_id));
}

void remember_pending_publish(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha) {
    worker::git(root_path, {"update-ref", pending_publish_ref(local_pr_id), merge_commit_sha});
}

void forget_pending_publish(const std::string& root_path, const Json& local_pr_id, const std::string& merge_commit_sha) {
    delete_pending_publish_ref(root_path, pending_publish_ref(local_pr_id), merge_commit_sha);
}

void delete_pending_publish_ref(const std::string& root_path, const std::string& ref, const std::string& merge_commit_sha) {
    worker::git(root_path, {"update-ref", "-d", ref, merge_commit_sha});
}

Json list_pending_publishes(const std::string& root_path) {
    const std::string output =
        worker::git(root_path, {"for-each-ref", "--format=%(refname)%09%(objectname)", kPendingPublishNamespace});
    Json out = Json::array();
    std::size_t start = 0;
    while (start <= output.size()) {
        std::size_t end = output.find('\n', start);
        if (end == std::string::npos) end = output.size();
        std::string line = output.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            const auto tab = line.find('\t');
            Json entry = Json::object();
            entry["ref"] = line.substr(0, tab);
            entry["mergeCommitSha"] = tab == std::string::npos ? Json() : Json(line.substr(tab + 1, line.find('\t', tab + 1) - tab - 1));
            out.push_back(entry);
        }
        start = end + 1;
    }
    return out;
}

std::string merge_failure_message(const FailureText& error) {
    return truncate_end(logic::redact_secret_lines(error_text(error, false)), kMaxBoardMessageLength);
}

Json write_merge_failure_log(const FailureText& error, const Json& repository, const Json& pull_request,
                             const Json& merge_root_path, const std::string& timestamp, std::ostream& stream) {
    // JSON.stringify drops undefined members, so a missing field is left out.
    Json record = Json::object();
    const auto put = [&record](const char* key, const Json* value) {
        if (value != nullptr) record[key] = *value;
    };
    record["timestamp"] = timestamp;
    record["level"] = "error";
    record["event"] = "local_pr_merge_failed";
    put("repository", field(&repository, "repository"));
    put("localPrId", field(&pull_request, "id"));
    put("number", field(&pull_request, "number"));
    put("headRef", field(&pull_request, "headRef"));
    put("baseRef", field(&pull_request, "baseRef"));
    record["mergeRootPath"] = merge_root_path;
    record["errorName"] = error.is_error ? error.name : "Error";
    record["detail"] = truncate_end(logic::redact_secret_lines(error_text(error, true)), kMaxLogDetailLength);
    stream << lapilli::json::stringify(record) << "\n";
    stream.flush();
    return record;
}

Json previous_review_snapshot(const Json* pull_request) {
    static const char* const kFields[] = {"id", "jobId", "headSha", "reviewedHeadSha", "reviewStages",
                                          "intentReviewCompleted", "anatomia", "ci", "leakage", "security",
                                          "reviewer", "reviewerOutput", "antipatterns", "runtimeVerification"};
    if (pull_request == nullptr || !(pull_request->is_object() || pull_request->is_array())) return Json(nullptr);
    Json snapshot = Json::object();
    if (!pull_request->is_object()) return snapshot;
    for (const char* name : kFields)
        if (pull_request->contains(name)) snapshot[name] = (*pull_request)[name];
    return snapshot;
}

std::string review_restart_message(const Json& pull_request, const std::string& reason) {
    static const std::vector<std::pair<std::string, std::string>> kReasonText = {
        {"manual", "再審査の依頼を受けました"},
        {"interrupted", "Revisor の再起動で中断された審査をやり直します"},
        {"stale_content", "審査後に差分の内容が変わったため、新しい内容で審査し直します"},
        {"risk_reassessment", "マージリスクが高いため、自動修正の後に全体を審査し直します"},
    };
    const std::string label = js::to_string(field(&pull_request, "repository")) + "#"
                              + js::to_string(field(&pull_request, "number"));
    const std::string lane = js::equals(field(&pull_request, "reviewLane"), "fast") ? " (ファストレーン)" : "";
    std::string text = reason;
    for (const auto& [key, value] : kReasonText)
        if (key == reason) text = value;
    return "🔁 Revisor 再審査開始: " + label + lane + "\n理由: " + text + "\n結果は審査完了時にあらためて通知します。";
}

Json notify_review_restart(const Json* pull_request, const std::string& reason, const Json* base_url,
                           const std::function<Json(const Json& message)>& notify) {
    const Json* session_id = js::coalesce(field(pull_request, "noticeSessionId"), field(pull_request, "sessionId"));
    if (!js::truthy(session_id) || !js::truthy(base_url)) return false;
    Json message = Json::object();
    message["baseUrl"] = *base_url;
    message["sessionId"] = *session_id;
    message["text"] = review_restart_message(*pull_request, reason);
    return notify(message);
}

PublicationCoordinator::PublicationCoordinator(std::optional<std::string> lock_path) : lock_path_(std::move(lock_path)) {}

Json PublicationCoordinator::run(const std::function<Json()>& operation) {
    if (!operation) js::throw_type_error("Publication operation must be a function.");
    // The chain owns ordering only: a failed publication still lets the next one run.
    std::lock_guard<std::mutex> ordered(chain_);
    if (!lock_path_ || lock_path_->empty()) return operation();
    Json result;
    cli::with_file_lock(*lock_path_, [&] { result = operation(); }, "publication");
    return result;
}

} // namespace revisor::merge
