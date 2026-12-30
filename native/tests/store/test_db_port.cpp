// Domain: persistent-review-state
// Ports of one state DB file on several threads, as the server's lanes and its retention sweep use them.
#include "cli/file_lock.hpp"
#include "store/db_port.hpp"
#include "store/revisor_db.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <future>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace revisor::store;
namespace stdfs = std::filesystem;

namespace {

struct TempDb {
    stdfs::path directory = stdfs::temp_directory_path() / ("revisor-db-port-test-" + revisor::cli::new_random_uuid());
    std::string path = lapilli::fs::to_utf8(directory / "revisor.db");
    ~TempDb() {
        std::error_code ignored;
        stdfs::remove_all(directory, ignored);
    }
};

std::int64_t count(Executor& db) { return query_one(db, "SELECT COUNT(*) AS n FROM meta")->integer("n"); }

} // namespace

LAPILLI_TEST("another thread reads while a transaction is open; the same thread may not") {
    const TempDb file;
    const auto writer = Db::open(file.path);
    writer->transaction([&](Tx& tx) {
        tx.exec("INSERT INTO meta (key, value) VALUES ('a', '1')");
        const std::int64_t seen = std::async(std::launch::async, [&] { return count(*Db::open(file.path)); }).get();
        LAPILLI_CHECK_EQ(seen, std::int64_t{0});
        bool refused = false;
        try {
            count(*writer);
        } catch (const DbPortMisuseError&) {
            refused = true;
        }
        LAPILLI_CHECK(refused);
    });
    LAPILLI_CHECK_EQ(count(*writer), std::int64_t{1});
}

#ifndef _WIN32
LAPILLI_TEST("looking for a legacy JSON state leaves the locks of an open port alone") {
    const TempDb file;
    const auto db = Db::open(file.path);
    (void)count(*db);
    // Another process asks for the lock with which SQLite learns that nobody else uses the file.
    const auto others_see_a_lock = [&file] {
        const pid_t child = ::fork();
        if (child == 0) {
            const int fd = ::open(file.path.c_str(), O_RDWR);
            struct flock lock {};
            lock.l_type = F_WRLCK;
            lock.l_whence = SEEK_SET;
            ::_exit(fd >= 0 && ::fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type != F_UNLCK ? 0 : 1);
        }
        int status = 0;
        ::waitpid(child, &status, 0);
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    LAPILLI_CHECK(others_see_a_lock());
    LAPILLI_CHECK(!displace_legacy_json(file.path));
    LAPILLI_CHECK(others_see_a_lock());
}
#endif

LAPILLI_TEST("writers on several threads take turns") {
    const TempDb file;
    Db::open(file.path);
    std::vector<std::future<void>> lanes;
    for (int lane = 0; lane < 4; ++lane) {
        lanes.push_back(std::async(std::launch::async, [&file, lane] {
            const auto db = Db::open(file.path);
            for (int i = 0; i < 25; ++i) {
                db->transaction([&](Tx& tx) {
                    tx.exec("INSERT INTO meta (key, value) VALUES (?, '')", {std::to_string(lane) + "/" + std::to_string(i)});
                });
            }
        }));
    }
    for (auto& lane : lanes) lane.get();
    LAPILLI_CHECK_EQ(count(*Db::open(file.path)), std::int64_t{100});
}
