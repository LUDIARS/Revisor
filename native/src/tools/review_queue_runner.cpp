// Domain: review-queue-scheduling
#include "tools/review_queue_runner.hpp"

#include "lapilli/fs.hpp"
#include "store/db_port.hpp"
#include "worker/review_queue.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace revisor::tools {

int run_review_queue(const std::string& directory) {
    using lapilli::Json;
    try {
        const auto root = lapilli::fs::from_utf8(directory);
        const auto path = root / "review-queue-v1.sqlite";
        if (directory.empty() || !std::filesystem::is_directory(root) || std::filesystem::is_symlink(path))
            throw std::invalid_argument("private directory required");
        std::string line;
        for (char c; std::cin.get(c) && c != '\n';) {
            if (line.size() >= 65536) throw std::invalid_argument("oversize");
            line.push_back(c);
        }
        const Json input = lapilli::json::parse_strict(line);
        if (input.at("op") != "init" && !std::filesystem::is_regular_file(path))
            throw std::invalid_argument("uninitialized");
        auto db = store::Db::open(lapilli::fs::to_utf8(path));
        const Json answer = db->transaction([&](store::Tx& tx) {
            if (input.at("op") == "init")
                tx.exec("CREATE TABLE review_queue_v1 (id INTEGER PRIMARY KEY CHECK(id=1), snapshot TEXT NOT NULL)");
            auto rows = tx.query("SELECT snapshot FROM review_queue_v1 WHERE id=1");
            Json pool = rows.empty() ? Json(nullptr) : lapilli::json::parse(rows.front().text("snapshot"));
            using namespace std::chrono;
            const auto now = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            Json reply = worker::review_queue_event(pool, input, now);
            tx.exec("INSERT OR REPLACE INTO review_queue_v1 VALUES(1,?)", {pool.dump()});
            return reply;
        });
        std::cout << answer.dump() << '\n';
        return 0;
    } catch (const std::exception&) {
        std::cerr << "review-queue: rejected event or unavailable private store\n";
        return 2;
    }
}

} // namespace revisor::tools
