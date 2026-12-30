// Domain: remote-publication
// The failure kinds of a publication carry their code (common/failure_code.hpp) whatever their text is.
#include "common/failure_code.hpp"
#include "merge/git_publication.hpp"
#include "merge/merge_errors.hpp"

#include "lapilli/test/check.hpp"

#include <string>
#include <vector>

using namespace revisor;
using merge::PushRequest;

namespace {

const std::string kBase(40, 'a');
const std::string kMerged(40, 'b');
const std::string kElsewhere(40, 'c');

/** A push over a GitHub whose base is `remote`; the push itself is refused. */
PushRequest request_with(const std::string& remote) {
    PushRequest request;
    request.repository = "Example/Tool";
    request.root_path = ".";
    request.base_ref = "main";
    request.expected_base_sha = kBase;
    request.merge_commit_sha = kMerged;
    request.remote_git = [remote](const std::string&, const std::vector<std::string>& args, const std::string&, const cli::Env&,
                                  bool) -> std::string {
        if (args.at(0) == "ls-remote") return remote + "\trefs/heads/main";
        throw worker::WorkspaceError("git push failed: 文面は何でもよい", 1);
    };
    // merge-base: the older of the two, or an unrelated commit for the moved base.
    request.run_git = [](const std::string&, const std::vector<std::string>& args) -> std::string {
        return args.at(1) == kElsewhere ? std::string(40, 'd') : kBase;
    };
    return request;
}

std::string code_of(const PushRequest& request) {
    try {
        merge::push_published_commit(request);
    } catch (const worker::WorkspaceError& error) {
        return error.code();
    }
    return "none";
}

} // namespace

LAPILLI_TEST("a refused push and a moved base are told apart by code") {
    LAPILLI_CHECK_EQ(code_of(request_with(kBase)), std::string(failure_code::push_rejected));
    LAPILLI_CHECK_EQ(code_of(request_with(kElsewhere)), std::string(failure_code::base_moved));
}

LAPILLI_TEST("a refused push keeps its text, name and exit code") {
    try {
        merge::push_published_commit(request_with(kBase));
        LAPILLI_CHECK(false);
    } catch (const worker::WorkspaceError& error) {
        LAPILLI_CHECK_EQ(std::string(error.what()), std::string("git push failed: 文面は何でもよい"));
        LAPILLI_CHECK_EQ(error.name(), std::string("Error"));
        LAPILLI_CHECK(error.exit_code() == 1);
    }
}

LAPILLI_TEST("the merge errors carry their code") {
    LAPILLI_CHECK_EQ(merge::MergeConflictError("x", {}).code(), std::string(failure_code::merge_conflict));
    LAPILLI_CHECK_EQ(merge::StaleReviewError("x", std::nullopt).code(), std::string(failure_code::stale_review));
}
