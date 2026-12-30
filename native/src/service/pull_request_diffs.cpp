// Domain: review-plan
#include "service/pull_request_diffs.hpp"

#include "common/js_ops.hpp"
#include "common/js_regex.hpp"
#include "common/js_value.hpp"
#include "worker/workspace.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace revisor::service {
namespace {

constexpr std::size_t kMaxCachedFileListings = 32;

void assert_revision(const Json* value, const std::string& label) {
    static const js::JsRegex sha("^[0-9a-f]{7,64}$", "i");
    if (!js::is_string(value) || !sha.test(value->get_ref<const std::string&>())) {
        throw js::ThrownError("Error", "Local PR has an invalid " + label + " revision.");
    }
}

std::string change_kind(char status) {
    switch (status) {
    case 'A': return "added";
    case 'D': return "deleted";
    case 'R': return "renamed";
    case 'C': return "copied";
    default: return "modified";
    }
}

const std::string& text_of(const Json& object, const char* key) { return object.at(key).get_ref<const std::string&>(); }

} // namespace

Json parse_changed_files(const std::string& output) {
    // String(output).split("\0").filter(Boolean)
    std::vector<std::string> fields;
    for (std::size_t start = 0; start < output.size();) {
        const std::size_t end = std::min(output.find('\0', start), output.size());
        if (end > start) fields.push_back(output.substr(start, end - start));
        start = end + 1;
    }
    Json files = Json::array();
    for (std::size_t index = 0; index < fields.size();) {
        const std::string kind = change_kind(fields[index++].front());
        Json previous = nullptr;
        if (kind == "renamed" || kind == "copied") {
            if (index < fields.size()) previous = fields[index];
            ++index;
        }
        if (index >= fields.size()) throw js::ThrownError("Error", "Git returned an incomplete changed-file record.");
        files.push_back(Json{{"status", kind}, {"path", fields[index++]}, {"previousPath", previous}});
    }
    return files;
}

PullRequestDiffs::PullRequestDiffs(PullRequestDiffsOptions options) : options_(std::move(options)) {
    if (!options_.get_pull_request || !options_.get_repository) {
        throw js::ThrownError("TypeError", "Pull-request diff service requires local PR and repository readers.");
    }
    if (!options_.run_git) {
        options_.run_git = [](const std::string& cwd, const std::vector<std::string>& args) { return worker::git(cwd, args); };
    }
}

PullRequestDiffs::Context PullRequestDiffs::context(const Json& id) const {
    Json pull_request = options_.get_pull_request(id);
    if (pull_request.is_discarded() || !js::truthy(&pull_request)) {
        throw js::ThrownError("Error", "Local PR was not found.");
    }
    assert_revision(js::get(&pull_request, "baseSha"), "base");
    assert_revision(js::get(&pull_request, "headSha"), "head");
    const Json* name = js::get(&pull_request, "repository");
    const Json repository = options_.get_repository(name == nullptr ? Json() : *name);
    const Json* root = repository.is_discarded() ? nullptr : js::get(&repository, "rootPath");
    if (!js::is_string(root) || root->get_ref<const std::string&>().empty()) {
        throw js::ThrownError("Error", "Local PR repository is not registered.");
    }
    return {std::move(pull_request), root->get<std::string>()};
}

Json PullRequestDiffs::files_of(const Context& context) {
    const std::string& base = text_of(context.pull_request, "baseSha");
    const std::string& head = text_of(context.pull_request, "headSha");
    const Json* id = js::get(&context.pull_request, "id");
    const std::string key = js::to_string(id) + ":" + base + ":" + head;
    {
        const std::lock_guard lock(mutex_);
        const auto cached = std::ranges::find(listings_, key, &std::pair<std::string, Json>::first);
        if (cached != listings_.end()) return cached->second;
    }
    const std::string output =
        options_.run_git(context.root_path, {"diff", "--no-ext-diff", "--name-status", "-z", "--find-renames", base, head, "--"});
    Json listing{{"pullRequestId", *id}, {"baseSha", base}, {"headSha", head}, {"files", parse_changed_files(output)}};
    const std::lock_guard lock(mutex_);
    if (std::ranges::find(listings_, key, &std::pair<std::string, Json>::first) == listings_.end()) {
        listings_.emplace_back(key, listing);
        if (listings_.size() > kMaxCachedFileListings) listings_.pop_front();
    }
    return listing;
}

Json PullRequestDiffs::files(const Json& id) { return files_of(context(id)); }

Json PullRequestDiffs::file_diff(const Json& id, const Json& path) {
    if (!path.is_string() || path.get_ref<const std::string&>().empty()) {
        throw js::ThrownError("TypeError", "A changed file path is required.");
    }
    const Context found = context(id);
    const Json listing = files_of(found);
    // Exact membership in the list git made is the authorization of the path given to git after `--` below.
    const Json& files = listing.at("files");
    const auto file = std::ranges::find_if(files, [&path](const Json& entry) { return entry.at("path") == path; });
    if (file == files.end()) throw js::ThrownError("Error", "Requested path is not part of this local PR.");
    std::string diff = options_.run_git(found.root_path,
                                        {"diff", "--no-ext-diff", "--no-color", "--find-renames", "--unified=3",
                                         text_of(found.pull_request, "baseSha"), text_of(found.pull_request, "headSha"), "--",
                                         path.get<std::string>()});
    return Json{{"pullRequestId", listing.at("pullRequestId")}, {"file", *file}, {"diff", std::move(diff)}};
}

} // namespace revisor::service
