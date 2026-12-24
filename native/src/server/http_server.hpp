// Domain: ui-http-boundary
// The HTTP/1.1 server under the Revisor API, the UI and the PR event WebSocket (src/server.mjs's
// node:http server and src/pr-websocket.mjs's "upgrade" listener).
//
// Lapilli::http::Server has no Upgrade path, so this is a small Boost.Beast server of its own:
//   - requests are read whole (headers up to 16 KiB like node:http, bodies up to body_bytes) and
//     handed to the request handler on a worker pool, so a slow handler never stalls the socket
//     loop or the WebSocket fan-out;
//   - a request with `Connection: upgrade` and an `Upgrade` header goes to the upgrade handler,
//     exactly where node:http raises "upgrade"; its answer is written raw (Revisor writes its 101
//     and its rejections by hand) and an accepted socket joins the broadcast set;
//   - WebSocket sockets read chunks and answer the way pr-websocket.mjs does (close on a close
//     frame, pong on a ping, drop a chunk over 64 KiB).
// Responses carry Content-Length (node:http sends `Transfer-Encoding: chunked` for the same
// writeHead + end; clients see the same body).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace revisor::server {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
    std::string method;
    /** request.url: the request target as sent ("/v1/x?y=1"). */
    std::string url;
    /** In arrival order, names as sent. */
    HeaderList raw_headers;
    std::string body;
    std::string remote_address;
    /** 0 for HTTP/1.0, 1 for HTTP/1.1. */
    int version_minor = 1;

    /**
     * request.headers[name] as node:http folds repeats: the first value for the fields node keeps
     * once (host, authorization, content-type, origin ...), "; " for cookie, ", " otherwise.
     */
    [[nodiscard]] std::optional<std::string> header(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    /** As written by writeHead, in order. Date / Connection / Content-Length are added. */
    HeaderList headers;
    std::string body;
};

/** What the upgrade handler decided. */
struct UpgradeAnswer {
    /** Bytes written to the socket as they are. */
    std::string raw;
    /** true: the socket stays open and joins the broadcast set; false: it closes after `raw`. */
    bool accepted = false;
};

using RequestHandler = std::function<HttpResponse(HttpRequest& request)>;
using UpgradeHandler = std::function<UpgradeAnswer(const HttpRequest& request)>;

struct HttpServerOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::size_t header_bytes = 16 * 1024;
    /** Larger than any route reads (push-guard: 1 MiB); a route applies its own limit. */
    std::size_t body_bytes = 2 * 1024 * 1024;
    std::size_t max_connections = 256;
    /** node:http headersTimeout / requestTimeout / keepAliveTimeout. */
    std::chrono::milliseconds headers_timeout{60000};
    std::chrono::milliseconds request_timeout{300000};
    std::chrono::milliseconds keep_alive_timeout{5000};
    unsigned handler_threads = 4;
};

class HttpServer {
public:
    HttpServer(HttpServerOptions options, RequestHandler handler, UpgradeHandler upgrade);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    /** Binds and listens; returns the port. Throws std::runtime_error (host, port in use). */
    std::uint16_t listen();
    /** Serves on a background thread; returns at once. */
    void start();
    /** Closes the listener, every connection and every WebSocket (a close frame first). */
    void stop();
    /** Waits until the server thread ends (after stop()). */
    void wait();
    /** Sends one text frame to every open WebSocket (thread safe). */
    void broadcast(const std::string& text);
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::size_t websocket_count() const noexcept;

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

/** websocketFrame(value, opcode): one unmasked final frame. */
std::string websocket_frame(std::string_view payload, unsigned opcode = 0x1);
/** websocketAccept(key): base64(SHA-1(key + GUID)). */
std::string websocket_accept(std::string_view key);
/** The IMF-fixdate node:http writes in Date ("Mon, 14 Dec 2026 11:37:40 GMT"). */
std::string http_date(std::chrono::system_clock::time_point when);

} // namespace revisor::server
