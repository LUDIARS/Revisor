// Domain: persistent-review-state
// The file one process holds. That a killed process lets go of it is in native/tests/serve/chain-owner.mjs.
#include "cli/file_lock.hpp"
#include "store/db_port.hpp"
#include "store/exclusive_file.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <string>

using revisor::store::ExclusiveFile;
namespace stdfs = std::filesystem;

namespace {

struct Directory {
    stdfs::path path = stdfs::temp_directory_path() / ("revisor-exclusive-file-test-" + revisor::cli::new_random_uuid());
    Directory() { stdfs::create_directories(path); }
    ~Directory() {
        std::error_code ignored;
        stdfs::remove_all(path, ignored);
    }
    std::string file(const char* name) const { return lapilli::fs::to_utf8(path / name); }
};

} // namespace

LAPILLI_TEST("one holder at a time, and the next once it lets go") {
    const Directory directory;
    auto first = ExclusiveFile::try_hold(directory.file("a"));
    LAPILLI_CHECK(first != nullptr);
    LAPILLI_CHECK(ExclusiveFile::try_hold(directory.file("a")) == nullptr);
    LAPILLI_CHECK(ExclusiveFile::try_hold(directory.file("a")) == nullptr); // a refusal does not loosen the hold
    LAPILLI_CHECK(ExclusiveFile::try_hold(directory.file("b")) != nullptr);
    first.reset();
    LAPILLI_CHECK(ExclusiveFile::try_hold(directory.file("a")) != nullptr);
}

LAPILLI_TEST("a file that cannot be made is an error, not a holder") {
    const Directory directory;
    bool thrown = false;
    try {
        (void)ExclusiveFile::try_hold(directory.file("none/a"));
    } catch (const revisor::store::SqliteError&) {
        thrown = true;
    }
    LAPILLI_CHECK(thrown);
}
