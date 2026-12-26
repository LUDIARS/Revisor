// Domain: remote-publication
// How the read of the changes names what is wrong with the versions it is given, on a real repository.
#include "merge/manual_release.hpp"

#include "cli/file_lock.hpp"
#include "common/failure_code.hpp"
#include "worker/workspace.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <optional>
#include <string>

using namespace revisor;
using lapilli::Json;

LAPILLI_TEST("a version that is not there has a code, and what is not the name of one is refused") {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / ("revisor-changes-" + cli::new_random_uuid());
    std::filesystem::create_directories(root);
    const std::string path = lapilli::fs::to_utf8(root);
    worker::git(path, {"init", "-q", "-b", "main"});
    worker::git(path, {"-c", "user.name=test", "-c", "user.email=test@localhost", "commit", "-q", "--allow-empty", "-m", "first"});
    const auto read = [&](const char* base, const std::optional<std::string>& from, const std::optional<std::string>& to) -> std::string {
        try {
            const Json changes = merge::collect_repository_changes({{"repository", "Example/Free"}, {"rootPath", path}, {"baseRef", base}}, from, to, Json::array());
            return std::to_string(changes["commits"].size());
        } catch (const worker::WorkspaceError& error) {
            return error.code().empty() ? "no code" : error.code();
        }
    };
    LAPILLI_CHECK(read("main", std::nullopt, std::nullopt) == "1" && read("main", "main", "HEAD") == "0");
    LAPILLI_CHECK(read("main", "v9", std::nullopt) == failure_code::revision_not_found);
    LAPILLI_CHECK(read("main", std::nullopt, "none") == failure_code::revision_not_found);
    LAPILLI_CHECK(read("main", "", "refs/heads/main") == "1");
    for (const char* value : {"-v1", "--all", "main..main", "main@{1}", "main other", "main\nother"}) {
        LAPILLI_CHECK(read("main", value, std::nullopt) == failure_code::invalid_argument);
        LAPILLI_CHECK(read("main", std::nullopt, value) == failure_code::invalid_argument);
    }
    LAPILLI_CHECK(read("none", std::nullopt, std::nullopt) == "no code");
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}
