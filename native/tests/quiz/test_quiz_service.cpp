// Domain: service-quiz
// QuizService with a real store and a model that only counts: how many generations run at once.
#include "quiz/quiz_service.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace revisor::quiz;
using lapilli::Json;

namespace {

struct Directory {
    std::filesystem::path path;
    Directory()
        : path(std::filesystem::temp_directory_path()
               / ("revisor-quiz-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        std::filesystem::create_directories(path);
    }
    ~Directory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

} // namespace

LAPILLI_TEST("at most two quizzes are generated at once, oldest first, and every one settles") {
    const Directory directory;
    QuizStore store(QuizStoreOptions{lapilli::fs::to_utf8(directory.path / "quiz.db"), {}, {}});
    std::atomic<int> running{0};
    std::atomic<int> most{0};
    std::mutex mutex;
    std::vector<std::string> subjects;

    QuizServiceOptions options;
    options.store = &store;
    options.list_repositories = [] { return Json::array({{{"repository", "Example/Tool"}, {"rootPath", "."}}}); };
    options.collect_daily = [](const Json&, const std::string& date) {
        return Json{{"kind", "daily"}, {"repository", "Example/Tool"}, {"subject", date}, {"documents", Json::array()}};
    };
    options.review = [&](const QuizReviewRequest& request) {
        const int now = ++running;
        int seen = most.load();
        while (seen < now && !most.compare_exchange_weak(seen, now)) {
        }
        {
            const std::lock_guard lock(mutex);
            for (int day = 1; day <= 6; ++day) {
                const std::string date = "2026-12-0" + std::to_string(day);
                if (request.prompt.find(date) != std::string::npos) subjects.push_back(date);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        --running;
        return Json{{"ok", false}, {"exitCode", 1}};
    };
    std::vector<std::string> ids;
    {
        QuizService service(options);
        for (int day = 1; day <= 6; ++day) {
            const Json date = "2026-12-0" + std::to_string(day);
            ids.push_back(service.request_daily(&date, nullptr)["quiz"]["id"].get<std::string>());
        }
        service.settled();
    }
    LAPILLI_CHECK(most.load() == 2);
    LAPILLI_CHECK(subjects.size() == 6);
    for (std::size_t index = 0; index < subjects.size(); ++index) {
        // Two run side by side, so a neighbour may overtake.
        const int day = subjects[index].back() - '1';
        LAPILLI_CHECK(std::abs(day - static_cast<int>(index)) <= 2);
    }
    for (const std::string& id : ids) LAPILLI_CHECK(store.get(id)["status"] == "failed");
}
