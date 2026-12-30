// Domain: pr-notification
// Delivery of the outcomes to Concordia: kept while it is away, sent once when it is back.
#include "worker/concordia_notices.hpp"

#include "cli/file_lock.hpp"

#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using namespace revisor::worker;
using lapilli::Json;
namespace stdfs = std::filesystem;

namespace {

struct Received {
    std::string url;
    std::string token;
    Json body;
};

/** A Concordia that answers `status` (nullopt: it is not running), and a clock moved by hand. */
struct Bench {
    stdfs::path directory = stdfs::temp_directory_path() / ("revisor-notices-test-" + revisor::cli::new_random_uuid());
    std::int64_t now = 1'000'000;
    std::optional<int> status;
    std::optional<std::string> token = "made-up-key";
    std::vector<Received> received;
    std::vector<std::string> log;
    int calls = 0;
    NoticeOutbox outbox{lapilli::fs::to_utf8(directory / "revisor.db"), {}, [this] { return now; }};

    NoticeSender sender() {
        NoticeSenderDeps deps;
        deps.outbox = &outbox;
        deps.token = [this] { return token; };
        deps.base_url = [] { return std::optional<std::string>("http://127.0.0.1:1/"); };
        deps.now = [this] { return now; };
        deps.log = [this](const std::string& line) { log.push_back(line); };
        deps.post = [this](const std::string& url, const std::string& key, const std::string& body,
                           std::string& reason) -> std::optional<int> {
            ++calls;
            if (!status) {
                reason = "no answer (connect)";
                return std::nullopt;
            }
            if (*status == 202) received.push_back({url, key, lapilli::json::parse(body)});
            return status;
        };
        return NoticeSender(std::move(deps));
    }
    /** `seconds` of passes, one a second. */
    void run(NoticeSender& sender, int seconds) {
        for (int i = 0; i < seconds; ++i, now += 1000) sender.pass();
    }
    ~Bench() {
        outbox.close();
        std::error_code ignored;
        stdfs::remove_all(directory, ignored);
    }
};

Json pull_request(const std::string& status, const std::string& check_status) {
    return Json{{"id", "lpr_1"}, {"repository", "Example/Tool"}, {"number", 7}, {"status", status}, {"checkStatus", check_status},
                {"jobId", "job_1"}, {"headSha", std::string(40, 'a')}, {"reasons", Json::array({"理由"})}, {"error", nullptr}};
}

std::string first_line(const std::string& text) { return text.substr(0, text.find('\n')); }

} // namespace

LAPILLI_TEST("the headlines are the ones Concordia reads") {
    const auto line = [](const Json& pr) { return first_line(terminal_notice(pr).value().text); };
    LAPILLI_CHECK_EQ(line(pull_request("merged", "test_ok")),
                     std::string("✅ Revisor レビュー完了: Example/Tool#7 は Test OK で自動マージされました。"));
    LAPILLI_CHECK_EQ(line(pull_request("open", "failed")),
                     std::string("⚠️ Revisor レビュー失敗: Example/Tool#7 は審査を完了できませんでした。"));
    LAPILLI_CHECK_EQ(line(pull_request("open", "action_required")),
                     std::string("🔴 Revisor レビュー完了: Example/Tool#7 はマージできません。"));
    Json bypassed = pull_request("merged", "test_ok");
    bypassed["bypassMerge"] = Json{{"reason", "復旧"}};
    LAPILLI_CHECK_EQ(line(bypassed), std::string("⚠️ Revisor バイパスマージ: Example/Tool#7"));
    for (const char* check_status : {"queued", "running"}) LAPILLI_CHECK(!terminal_notice(pull_request("open", check_status)));
    LAPILLI_CHECK(!terminal_notice(pull_request("closed", "test_ok")));
}

LAPILLI_TEST("the kind, the repository and the number travel beside the text") {
    Bench bench;
    NoticeSender sender = bench.sender();
    bench.status = 202;
    const auto sent = [&](const Json& pr) {
        bench.outbox.add(*terminal_notice(pr));
        sender.pass();
        return bench.received.back().body;
    };
    Json bypassed = pull_request("merged", "action_required");
    bypassed["id"] = "lpr_2";
    bypassed["bypassMerge"] = Json{{"reason", "復旧"}};
    const std::vector<std::pair<Json, std::string>> cases = {
        {pull_request("merged", "test_ok"), "merged"},
        {bypassed, "bypass_merged"},
        {pull_request("open", "failed"), "failed"},
        {pull_request("open", "action_required"), "action_required"},
        {pull_request("open", "test_ok"), "review_passed"},
    };
    for (const auto& [pr, event] : cases) {
        const Json body = sent(pr);
        LAPILLI_CHECK_EQ(body["event"].get<std::string>(), event);
        LAPILLI_CHECK_EQ(body["repository"].get<std::string>(), std::string("Example/Tool"));
        LAPILLI_CHECK(body["prNumber"].is_number_integer() && body["prNumber"] == 7);
    }
    // Concordia refuses the notice when these are not in its form, so then the text goes alone.
    Json odd = pull_request("open", "failed");
    odd["id"] = "lpr_3";
    odd["repository"] = "名前 に空白";
    const Json alone = sent(odd);
    LAPILLI_CHECK(!alone.contains("event") && !alone.contains("repository") && !alone.contains("prNumber"));
}

LAPILLI_TEST("one outcome is one notice, a new attempt is another") {
    Bench bench;
    const Json failed = pull_request("open", "failed");
    LAPILLI_CHECK(bench.outbox.add(*terminal_notice(failed)));
    LAPILLI_CHECK(!bench.outbox.add(*terminal_notice(failed)));
    Json again = failed;
    again["jobId"] = "job_2";
    LAPILLI_CHECK(bench.outbox.add(*terminal_notice(again)));
}

LAPILLI_TEST("notices written while Concordia is away arrive once, in order, when it is back") {
    Bench bench;
    NoticeSender sender = bench.sender();
    bench.outbox.add({"1", "一つ目"});
    bench.outbox.add({"2", "二つ目"});
    const std::int64_t written = bench.now;
    bench.run(sender, 600);
    LAPILLI_CHECK(bench.received.empty());
    // 2, 4, 8, 16, 32, then every 60 seconds.
    LAPILLI_CHECK(bench.calls >= 12 && bench.calls <= 16);
    LAPILLI_CHECK_EQ(bench.log.size(), std::size_t{1});
    bench.status = 202;
    bench.run(sender, 61);
    LAPILLI_CHECK_EQ(bench.received.size(), std::size_t{2});
    LAPILLI_CHECK_EQ(bench.received[0].body["text"].get<std::string>(), std::string("一つ目"));
    LAPILLI_CHECK_EQ(bench.received[1].body["text"].get<std::string>(), std::string("二つ目"));
    LAPILLI_CHECK_EQ(bench.received[0].body["ts"].get<std::int64_t>(), written);
    LAPILLI_CHECK_EQ(bench.received[0].url, std::string("http://127.0.0.1:1/v1/revisor/notices"));
    LAPILLI_CHECK_EQ(bench.received[0].token, std::string("made-up-key"));
    LAPILLI_CHECK_EQ(bench.log.back(), std::string("Revisor delivers notices to Concordia again."));
    bench.run(sender, 600);
    LAPILLI_CHECK_EQ(bench.received.size(), std::size_t{2});
    LAPILLI_CHECK(!bench.outbox.add({"1", "一つ目"}));
}

LAPILLI_TEST("a wrong key holds the notices back until it is right") {
    Bench bench;
    NoticeSender sender = bench.sender();
    bench.status = 401;
    bench.outbox.add({"1", "結果"});
    bench.run(sender, 30);
    LAPILLI_CHECK(bench.outbox.front().has_value());
    for (const std::string& line : bench.log) LAPILLI_CHECK(line.find("made-up-key") == std::string::npos);
    bench.token.reset();
    const int before = bench.calls;
    bench.run(sender, 120);
    LAPILLI_CHECK_EQ(bench.calls, before);
    bench.token = "the-right-one";
    bench.status = 202;
    bench.run(sender, 2);
    LAPILLI_CHECK_EQ(bench.received.size(), std::size_t{1});
}

LAPILLI_TEST("a refused or a week-old notice does not hold up the next") {
    Bench bench;
    NoticeSender sender = bench.sender();
    bench.outbox.add({"old", "古い"});
    bench.now += NoticeSender::kExpiryMs + 1;
    bench.outbox.add({"bad", "壊れた"});
    bench.status = 400;
    sender.pass();
    LAPILLI_CHECK_EQ(bench.calls, 1);
    LAPILLI_CHECK(!bench.outbox.front());
    bench.status = 202;
    bench.outbox.add({"good", "新しい"});
    sender.pass();
    LAPILLI_CHECK_EQ(bench.received.size(), std::size_t{1});
}
