// Domain: remote-publication
// What a followed squash merge reports, on a real repository with a publication the test decides.
#include "merge/local_merge.hpp"

#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "merge/merge_errors.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using namespace revisor;
using lapilli::Json;
using merge::MergeStep;
using merge::PublishEffect;
namespace stdfs = std::filesystem;

namespace {

struct Notes : merge::MergeProgress {
    std::string text;
    bool entered() override { return true; }
    void passed(MergeStep step, const Json& result) override {
        text += std::to_string(static_cast<int>(step)) + (result.contains("reused") && result["reused"] == true ? "r " : " ");
    }
    void missed(MergeStep) override { text += "missed "; }
    void publish_failed(PublishEffect effect) override {
        text += effect == PublishEffect::None ? "none " : effect == PublishEffect::Committed ? "committed " : "unknown ";
    }
};

struct Repository {
    const stdfs::path root = stdfs::temp_directory_path() / ("revisor-merge-progress-" + cli::new_random_uuid());
    Notes notes;
    merge::SquashMergeRequest request;
    std::string base;

    Repository() {
        stdfs::create_directories(root);
        git({"init", "-q", "-b", "main"});
        write("file.txt", "first\n");
        write(".revisor-version", "0.1.0\n");
        base = commit("first");
        git({"switch", "-q", "-c", "feat/ready"});
        write("file.txt", "second\n");
        const std::string head = commit("second");
        git({"switch", "-q", "--detach", "main"});
        request.repository = {{"repository", "Example/Free"}, {"rootPath", path()}};
        request.pull_request = {{"id", "pr-1"}, {"number", 1}, {"status", "open"}, {"checkStatus", "test_ok"}, {"title", "t"}, {"body", "b"},
                                {"headRef", "feat/ready"}, {"baseRef", "main"}, {"headSha", head}, {"reviewedHeadSha", head}};
        request.scan = [](const std::string&, const std::string&, const cli::Env&) { return Json{{"status", "passed"}, {"totalFindings", 0}}; };
        request.log = [](const std::string&) {};
        request.log_event = [](const std::string&, const Json&, const std::string&) {};
        request.progress = &notes;
    }
    ~Repository() {
        std::error_code ignored;
        stdfs::remove_all(root, ignored);
    }
    std::string path() const { return lapilli::fs::to_utf8(root); }
    std::string git(std::vector<std::string> args) const {
        std::vector<std::string> all{"-c", "user.name=test", "-c", "user.email=test@localhost"};
        all.insert(all.end(), args.begin(), args.end());
        return worker::git(path(), all);
    }
    void write(const char* name, const char* text) const { std::ofstream(root / name, std::ios::binary) << text; }
    std::string commit(const char* message) const {
        git({"add", "-A"});
        git({"commit", "-q", "-m", message});
        return git({"rev-parse", "HEAD"});
    }
};

Json published(const merge::PublishRequest& request) { return {{"mergeCommitSha", request.merge_commit_sha}, {"publication", "published"}}; }
[[noreturn]] void cut() { throw merge::WorkspaceError("the connection was cut", 128, "Error", failure_code::push_rejected); }

/** Merges with a publication that breaks once, after which `base` is on the hosting service. */
std::string merge_with_cut(const std::function<Json(const Repository&, const std::string& merge_sha)>& remote_base, bool& merged) {
    Repository r;
    int tries = 0;
    std::string merge_sha;
    r.request.publish = [&](const merge::PublishRequest& request) {
        merge_sha = request.merge_commit_sha;
        if (++tries == 1) cut();
        return published(request);
    };
    r.request.read_published_base = [&](const Json&, const std::string&, const cli::Env&) { return remote_base(r, merge_sha); };
    try {
        (void)merge::squash_merge_local_pull_request(r.request);
        merged = true;
    } catch (const merge::WorkspaceError& error) {
        merged = false;
        LAPILLI_CHECK(error.code() == failure_code::push_rejected);
    }
    LAPILLI_CHECK((r.git({"rev-parse", "main"}) == merge_sha) == merged);
    return r.notes.text;
}

} // namespace

LAPILLI_TEST("a merge reports its steps in order") {
    Repository r;
    r.request.publish = published;
    (void)merge::squash_merge_local_pull_request(r.request);
    LAPILLI_CHECK(r.notes.text == "1 2 3 4 ");
}

LAPILLI_TEST("after a broken push the hosting service is asked what arrived") {
    bool merged = false;
    LAPILLI_CHECK(merge_with_cut([](const Repository&, const std::string& sha) { return Json(sha); }, merged) == "1 2 3 committed 4 " && merged);
    LAPILLI_CHECK(merge_with_cut([](const Repository& r, const std::string&) { return Json(r.base); }, merged) == "1 2 3 none " && !merged);
    LAPILLI_CHECK(merge_with_cut([](const Repository&, const std::string&) -> Json { throw std::runtime_error("offline"); }, merged) == "1 2 3 unknown " && !merged);
}

LAPILLI_TEST("a prepared merge of an earlier attempt is sent as it is, and nobody has to follow") {
    Repository r;
    int tries = 0;
    r.request.publish = [&](const merge::PublishRequest& request) {
        if (++tries == 1) cut();
        return published(request);
    };
    r.request.read_published_base = [&](const Json&, const std::string&, const cli::Env&) { return Json(r.base); };
    r.request.progress = nullptr;
    LAPILLI_CHECK_THROWS_AS((void)merge::squash_merge_local_pull_request(r.request), merge::WorkspaceError);
    r.request.progress = &r.notes;
    (void)merge::squash_merge_local_pull_request(r.request);
    LAPILLI_CHECK(r.notes.text == "1 2r 3r 4 ");
}
