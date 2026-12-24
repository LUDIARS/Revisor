// Domain: native-parity
#include "tools/serve_bridge.hpp"

#include "server/http_server.hpp"
#include "server/request_handler.hpp"
#include "server/ui_pages.hpp"

#include "lapilli/json.hpp"

#include <condition_variable>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#ifndef REVISOR_PACKAGE_VERSION
#define REVISOR_PACKAGE_VERSION ""
#endif

namespace revisor::tools {

namespace {

using lapilli::Json;

/** Serialises asks: one question on stdout, its answer from the reader thread. */
class Channel {
public:
    Json ask(const Json& question) {
        std::unique_lock ask_lock(ask_mutex_);
        {
            std::lock_guard out_lock(out_mutex_);
            std::cout << lapilli::json::stringify(question) << "\n" << std::flush;
        }
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return reply_.has_value() || closed_; });
        if (!reply_) throw std::runtime_error("serve-bridge: the harness closed stdin");
        Json reply = std::move(*reply_);
        reply_.reset();
        return reply;
    }

    void answer(Json reply) {
        std::lock_guard lock(mutex_);
        reply_ = std::move(reply);
        ready_.notify_all();
    }

    void close() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_all();
    }

    void say(const Json& line) {
        std::lock_guard out_lock(out_mutex_);
        std::cout << lapilli::json::stringify(line) << "\n" << std::flush;
    }

private:
    std::mutex ask_mutex_;
    std::mutex out_mutex_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::optional<Json> reply_;
    bool closed_ = false;
};

class BridgeServices final : public server::Services {
public:
    explicit BridgeServices(Channel& channel) : channel_(channel) {}

    bool has(std::string_view name) override {
        Json question = Json::object();
        question["ask"] = "has";
        question["name"] = std::string(name);
        const Json reply = channel_.ask(question);
        return reply.value("value", false);
    }

    Json call(std::string_view name, const Json& args, std::string* identity) override {
        Json question = Json::object();
        question["ask"] = "service";
        question["name"] = std::string(name);
        Json wire = args;
        server::strip_undefined(wire);
        question["args"] = std::move(wire);
        Json reply = channel_.ask(question);
        if (identity != nullptr) *identity = reply.value("identity", std::string());
        if (auto error = reply.find("error"); error != reply.end()) {
            server::ServiceError thrown(error->value("name", std::string("Error")), error->value("message", std::string()),
                                        error->value("isError", true));
            if (auto status = error->find("status"); status != error->end() && status->is_number()) {
                thrown.status = status->get<double>();
            }
            if (auto body = error->find("body"); body != error->end()) thrown.body = *body;
            throw thrown;
        }
        if (reply.value("undefined", false)) return server::undefined_value();
        return reply.value("value", Json(nullptr));
    }

private:
    Channel& channel_;
};

} // namespace

int run_serve_bridge() {
    std::ios::sync_with_stdio(false);
    // Tied, every read of the next line would flush std::cout from this thread while a handler
    // thread is writing its question, and the question could go out twice.
    std::cin.tie(nullptr);
    std::string line;
    if (!std::getline(std::cin, line)) return 2;
    const Json start = Json::parse(line);
    lapilli::process::EnvList env;
    const Json env_object = start.value("env", Json::object());
    for (const auto& [key, value] : env_object.items()) {
        env.emplace_back(key, value.get<std::string>());
    }
    Channel channel;
    BridgeServices services(channel);
    server::RequestHandlerOptions options;
    options.env = cli::Env(std::move(env));
    options.cwd = start.value("cwd", std::string());
    options.session_token = start.value("sessionToken", std::string());
    options.manifest_version = REVISOR_PACKAGE_VERSION;
    // The pages are the embedded ones the real server serves, so the parity covers them too.
    options.render_page = [](std::string_view pathname, const std::string& token) {
        return server::render_embedded_page(pathname, token);
    };
    std::optional<server::RequestRouter> router;
    try {
        router.emplace(services, std::move(options));
    } catch (const std::exception& error) {
        Json failed = Json::object();
        failed["startError"] = error.what();
        channel.say(failed);
        return 1;
    }
    const bool ui_only = start.value("mode", std::string()) == "ui";
    std::mutex remote_mutex;
    std::optional<std::string> remote;
    const auto apply_remote = [&](server::HttpRequest& request) {
        std::lock_guard lock(remote_mutex);
        if (remote) request.remote_address = *remote;
    };
    server::HttpServerOptions server_options;
    server_options.handler_threads = 2;
    server::HttpServer http(
        server_options,
        [&](server::HttpRequest& request) {
            apply_remote(request);
            return ui_only ? router->handle_ui(request) : router->handle(request);
        },
        [&](const server::HttpRequest& request) {
            server::HttpRequest copy = request;
            apply_remote(copy);
            return router->upgrade(copy);
        });
    Json ready = Json::object();
    ready["port"] = http.listen();
    http.start();
    channel.say(ready);
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        Json message = Json::parse(line);
        if (auto reply = message.find("reply"); reply != message.end()) {
            Json answer = *reply;
            if (auto identity = message.find("identity"); identity != message.end()) answer["identity"] = *identity;
            channel.answer(std::move(answer));
        } else if (auto event = message.find("publish"); event != message.end()) {
            http.broadcast(lapilli::json::stringify(*event));
        } else if (auto address = message.find("remote"); address != message.end()) {
            {
                std::lock_guard lock(remote_mutex);
                remote = address->is_string() ? std::optional<std::string>(address->get<std::string>()) : std::nullopt;
            }
            // The request that needs this address comes over the socket: without an answer here it
            // could be handled before this line was read.
            Json done = Json::object();
            done["remoteSet"] = true;
            channel.say(done);
        } else if (message.value("stop", false)) {
            break;
        }
    }
    channel.close();
    http.stop();
    http.wait();
    return 0;
}

} // namespace revisor::tools
