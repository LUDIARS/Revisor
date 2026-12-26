// Domain: ui-http-boundary
// @spec SPEC-NATIVE-FUZZ
// One HTTP request through the router: method, target, headers and body.
//
// Input: the method, the target and the headers ("name: value") on a line each, an empty line, the
// body. Host, the session token and the caller's address are set, so the input gets past the door.
#include "fuzz_support.hpp"
#include "server/request_handler.hpp"

namespace {

using lapilli::Json;

/** Answers every call with a value of the shape the real service gives. */
class CannedServices final : public revisor::server::Services {
public:
    bool has(std::string_view) override { return true; }
    Json call(std::string_view name, const Json&, std::string* identity) override {
        if (identity != nullptr) identity->clear();
        static const Json repository = Json::parse(R"({"repository":"LUDIARS/Example","path":"/repos/example","baseRef":"main"})");
        static const Json pull_request =
            Json::parse(R"({"id":"pr-1","repository":"LUDIARS/Example","number":1,"title":"t","status":"open","headSha":"a"})");
        if (name.find("list") != std::string_view::npos || name.find("List") != std::string_view::npos) {
            return Json::array({name.find("epositor") != std::string_view::npos ? repository : pull_request});
        }
        if (name.find("epository") != std::string_view::npos) return repository;
        return pull_request;
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace revisor;
    static CannedServices services;
    static server::RequestRouter router = [] {
        server::RequestHandlerOptions options;
        options.session_token = "session";
        options.manifest_version = "0.0.0";
        options.render_page = [](std::string_view, const std::string&) { return std::optional<std::string>("page"); };
        return server::RequestRouter(services, std::move(options));
    }();
    const std::string input = fuzz::text_of(data, size);
    std::string_view rest = input;
    server::HttpRequest request;
    request.method = fuzz::take_line(rest);
    request.url = fuzz::take_line(rest);
    request.remote_address = "127.0.0.1";
    request.raw_headers = {{"Host", "127.0.0.1:4240"}, {"X-Revisor-Session", "session"}};
    while (!rest.empty()) {
        const std::string_view line = fuzz::take_line(rest);
        if (line.empty()) break;
        const std::size_t colon = line.find(": ");
        if (colon != std::string_view::npos) request.raw_headers.emplace_back(line.substr(0, colon), line.substr(colon + 2));
    }
    request.body = rest;
    static_cast<void>(router.upgrade(request));
    server::HttpRequest ui = request;
    const server::HttpResponse page = router.handle_ui(ui);
    const server::HttpResponse answer = router.handle(request);
    fuzz::require(page.status >= 100 && page.status <= 599 && answer.status >= 100 && answer.status <= 599,
                  "every request gets an HTTP status");
    return 0;
}
