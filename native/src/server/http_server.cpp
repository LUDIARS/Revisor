// Domain: ui-http-boundary
#include "server/http_server.hpp"

#include "common/bytes.hpp"
#include "common/js_date.hpp"
#include "server/websocket_reader.hpp"

#include "lapilli/crypto.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_set>

namespace revisor::server {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = beast::http;
using tcp = asio::ip::tcp;

namespace {

/** node:http hands header values and request.url over as latin1 strings: one code point per byte. */
std::string latin1_to_utf8(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (const char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x80) {
            out += c;
        } else {
            out += static_cast<char>(0xC0 | (byte >> 6));
            out += static_cast<char>(0x80 | (byte & 0x3F));
        }
    }
    return out;
}


constexpr std::size_t kWebSocketChunkBytes = 16 * 1024;
constexpr const char* kBadRequest = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
constexpr const char* kHeadersTooLarge = "HTTP/1.1 431 Request Header Fields Too Large\r\nConnection: close\r\n\r\n";
constexpr const char* kPayloadTooLarge = "HTTP/1.1 413 Payload Too Large\r\nConnection: close\r\n\r\n";
constexpr const char* kRequestTimeout = "HTTP/1.1 408 Request Timeout\r\nConnection: close\r\n\r\n";

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size()
        && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

/** The fields node:http keeps once (the first value wins): _http_incoming.js matchKnownFields. */
bool kept_once(std::string_view name) {
    static const std::unordered_set<std::string> fields = {
        "age", "authorization", "content-length", "content-type", "etag", "expires", "from", "host",
        "if-modified-since", "if-unmodified-since", "last-modified", "location", "max-forwards",
        "proxy-authorization", "referer", "retry-after", "server", "user-agent"};
    return fields.contains(std::string(name));
}

/** A comma-separated header value holds `token` (case-insensitive), as llhttp reads Connection. */
bool has_token(std::string_view value, std::string_view token) {
    std::size_t start = 0;
    while (start <= value.size()) {
        std::size_t end = value.find(',', start);
        if (end == std::string_view::npos) end = value.size();
        std::string_view part = value.substr(start, end - start);
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (iequals(part, token)) return true;
        start = end + 1;
    }
    return false;
}

} // namespace

std::optional<std::string> HttpRequest::header(std::string_view name) const {
    const std::string wanted = lower(name);
    std::optional<std::string> out;
    for (const auto& [key, value] : raw_headers) {
        if (!iequals(key, wanted)) continue;
        if (!out) {
            out = value;
            continue;
        }
        if (kept_once(wanted)) continue;
        *out += wanted == "cookie" ? "; " : ", ";
        *out += value;
    }
    return out;
}

std::string websocket_frame(std::string_view payload, unsigned opcode) {
    std::string frame;
    frame.push_back(static_cast<char>(0x80u | (opcode & 0x0fu)));
    const std::size_t size = payload.size();
    if (size <= 125) {
        frame.push_back(static_cast<char>(size));
    } else if (size <= 0xffff) {
        frame.push_back(static_cast<char>(126));
        frame.push_back(static_cast<char>((size >> 8) & 0xffu));
        frame.push_back(static_cast<char>(size & 0xffu));
    } else {
        frame.push_back(static_cast<char>(127));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<char>((static_cast<std::uint64_t>(size) >> shift) & 0xffu));
        }
    }
    frame.append(payload);
    return frame;
}

std::string websocket_accept(std::string_view key) {
    const std::string input = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (EVP_Digest(input.data(), input.size(), digest.data(), &length, EVP_sha1(), nullptr) != 1) {
        throw std::runtime_error("SHA-1 failed");
    }
    return lapilli::crypto::base64_encode(std::string_view(js::as_chars(digest.data()), length));
}

namespace http_server_detail {

class Connection;

struct Shared {
    HttpServerOptions options;
    RequestHandler handler;
    UpgradeHandler upgrade;
    asio::io_context io;
    std::unique_ptr<asio::thread_pool> pool;
    std::mutex mutex;
    std::vector<std::weak_ptr<Connection>> connections;
    std::atomic<bool> stopping{false};
    std::atomic<std::size_t> websockets{0};
    std::atomic<std::uint64_t> next_socket{1};
};

class Connection : public std::enable_shared_from_this<Connection> {
public:
    Connection(std::shared_ptr<Shared> shared, tcp::socket socket)
        : shared_(std::move(shared)), socket_(std::move(socket)), timer_(socket_.get_executor()) {
        beast::error_code ignored;
        const auto endpoint = socket_.remote_endpoint(ignored);
        if (!ignored) {
            auto address = endpoint.address();
            // node reports an IPv4-mapped peer as "::ffff:a.b.c.d" only on a dual-stack listener;
            // Revisor listens on 127.0.0.1, so the peer is plain IPv4 there.
            remote_ = address.to_string();
        }
    }

    void start() { read_header(true); }

    [[nodiscard]] bool websocket() const noexcept { return websocket_; }
    /** 0 for a connection that is no WebSocket. */
    [[nodiscard]] std::uint64_t socket_id() const noexcept { return socket_id_; }

    /** On the I/O thread. */
    void send_frame(std::string frame) {
        if (!websocket_ || closed_) return;
        queue(std::move(frame));
    }

    /** On the I/O thread: a close frame after what is already queued. */
    void end() {
        if (!websocket_ || closed_ || ending_) return;
        ending_ = true;
        queue(websocket_frame("", 0x8));
    }

    /** On the I/O thread: pr-websocket's close() (end with a close frame, then destroy). */
    void shutdown() {
        if (closed_) return;
        if (websocket_) {
            beast::error_code ignored;
            const std::string frame = websocket_frame("", 0x8);
            asio::write(socket_, asio::buffer(frame), ignored);
        }
        close();
    }

    void close() {
        if (closed_) return;
        closed_ = true;
        timer_.cancel();
        beast::error_code ignored;
        socket_.shutdown(tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
        if (!websocket_) return;
        shared_->websockets.fetch_sub(1);
        tell([id = socket_id_](const WebSocketHandler& handler) {
            if (handler.on_close) handler.on_close(id);
        });
    }

private:
    void arm(std::chrono::milliseconds after, bool answer_timeout) {
        timer_.expires_after(after);
        timer_.async_wait([self = shared_from_this(), answer_timeout](const beast::error_code& error) {
            if (error || self->closed_) return;
            if (answer_timeout) {
                self->write_raw_and_close(kRequestTimeout);
            } else {
                self->close();
            }
        });
    }

    void read_header(bool first) {
        parser_.emplace();
        parser_->header_limit(static_cast<std::uint32_t>(shared_->options.header_bytes));
        parser_->body_limit(shared_->options.body_bytes);
        // node: keepAliveTimeout while idle between requests, headersTimeout once bytes arrive.
        arm(first || buffer_.size() > 0 ? shared_->options.headers_timeout : shared_->options.keep_alive_timeout,
            !(first == false && buffer_.size() == 0));
        bhttp::async_read_header(socket_, buffer_, *parser_,
                                 [self = shared_from_this()](const beast::error_code& error, std::size_t) {
                                     self->on_header(error);
                                 });
    }

    void on_header(const beast::error_code& error) {
        if (closed_) return;
        if (error) {
            fail(error);
            return;
        }
        auto& message = parser_->get();
        HttpRequest request;
        request.method = std::string(message.method_string());
        request.url = latin1_to_utf8(message.target());
        request.version_minor = message.version() % 10;
        request.remote_address = remote_;
        for (const auto& field : message) {
            request.raw_headers.emplace_back(latin1_to_utf8(field.name_string()), latin1_to_utf8(field.value()));
        }
        const auto upgrade = request.header("upgrade");
        const auto connection = request.header("connection");
        if ((upgrade && connection && has_token(*connection, "upgrade")) || request.method == "CONNECT") {
            on_upgrade(request);
            return;
        }
        if (const auto expect = request.header("expect"); expect && iequals(*expect, "100-continue") && request.version_minor == 1) {
            beast::error_code ignored;
            asio::write(socket_, asio::buffer(std::string_view("HTTP/1.1 100 Continue\r\n\r\n")), ignored);
        }
        arm(shared_->options.request_timeout, true);
        bhttp::async_read(socket_, buffer_, *parser_,
                          [self = shared_from_this(), request = std::move(request)](const beast::error_code& read_error,
                                                                                     std::size_t) mutable {
                              self->on_body(read_error, std::move(request));
                          });
    }

    void on_body(const beast::error_code& error, HttpRequest request) {
        if (closed_) return;
        if (error) {
            fail(error);
            return;
        }
        timer_.cancel();
        request.body = std::move(parser_->get().body());
        keep_alive_ = parser_->get().keep_alive();
        head_ = request.method == "HEAD";
        asio::post(*shared_->pool, [self = shared_from_this(), request = std::move(request)]() mutable {
            HttpResponse response;
            try {
                response = self->shared_->handler(request);
            } catch (...) {
                response.status = 500;
                response.headers = {{"Content-Type", "application/json; charset=utf-8"}};
                response.body = R"({"error":"Internal error."})";
            }
            asio::post(self->socket_.get_executor(), [self, response = std::move(response)]() mutable {
                self->respond(std::move(response));
            });
        });
    }

    void respond(HttpResponse response) {
        if (closed_) return;
        if (shared_->stopping) keep_alive_ = false;
        std::string out = "HTTP/1.1 " + std::to_string(response.status) + " ";
        out += std::string(bhttp::obsolete_reason(static_cast<bhttp::status>(response.status)));
        out += "\r\n";
        for (const auto& [name, value] : response.headers) out += name + ": " + value + "\r\n";
        out += "Date: " + js::utc_time(js::now_millis()) + "\r\n";
        out += keep_alive_ ? "Connection: keep-alive\r\nKeep-Alive: timeout=5\r\n" : "Connection: close\r\n";
        out += "Content-Length: " + std::to_string(response.body.size()) + "\r\n\r\n";
        if (!head_) out += response.body;
        auto data = std::make_shared<std::string>(std::move(out));
        asio::async_write(socket_, asio::buffer(*data),
                          [self = shared_from_this(), data](const beast::error_code& error, std::size_t) {
                              if (error || !self->keep_alive_) {
                                  self->close();
                                  return;
                              }
                              self->read_header(false);
                          });
    }

    void on_upgrade(const HttpRequest& request) {
        timer_.cancel();
        UpgradeAnswer answer;
        try {
            answer = shared_->upgrade ? shared_->upgrade(request) : UpgradeAnswer{kBadRequest, false};
        } catch (...) {
            answer = {"HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", false};
        }
        if (!answer.accepted) {
            write_raw_and_close(std::move(answer.raw));
            return;
        }
        websocket_ = true;
        socket_id_ = shared_->next_socket.fetch_add(1);
        messages_.emplace(asio::make_strand(shared_->pool->get_executor()));
        reader_.emplace(shared_->options.websocket_message_bytes);
        shared_->websockets.fetch_add(1);
        tell([id = socket_id_](const WebSocketHandler& handler) {
            if (handler.on_open) handler.on_open(id);
        });
        beast::error_code ignored;
        socket_.set_option(tcp::no_delay(true), ignored);
        // Bytes the client sent after the handshake are the `head` pr-websocket.mjs ignores.
        buffer_.consume(buffer_.size());
        queue(std::move(answer.raw));
        read_chunk();
    }

    void read_chunk() {
        socket_.async_read_some(asio::buffer(chunk_),
                                [self = shared_from_this()](const beast::error_code& error, std::size_t size) {
                                    self->on_chunk(error, size);
                                });
    }

    void on_chunk(const beast::error_code& error, std::size_t size) {
        if (closed_) return;
        if (error) {
            close();
            return;
        }
        reader_->append(std::string_view(chunk_.data(), size));
        while (auto message = reader_->next()) {
            if (message->opcode == 0x8) {
                end();
                return;
            }
            if (message->opcode == 0x9) queue(websocket_frame("", 0xA));
            if (message->opcode != 0x1) continue;
            tell([id = socket_id_, text = std::move(message->payload)](const WebSocketHandler& handler) mutable {
                if (handler.on_text) handler.on_text(id, std::move(text));
            });
        }
        if (reader_->failed()) end();
        else read_chunk();
    }

    /** Calls the handler of the pages' messages, in order for this socket and off the I/O thread. */
    template <class Call>
    void tell(Call call) {
        asio::post(*messages_, [shared = shared_, call = std::move(call)]() mutable {
            try {
                call(shared->options.sockets);
            } catch (const std::exception& error) {
                std::cerr << "Revisor could not handle a page's message: " << error.what() << "\n" << std::flush;
            }
        });
    }

    void queue(std::string data) {
        if (closed_) return;
        outbox_bytes_ += data.size();
        if (websocket_ && outbox_bytes_ > shared_->options.websocket_backlog_bytes) {
            close();
            return;
        }
        outbox_.push_back(std::move(data));
        if (outbox_.size() == 1) write_next();
    }

    void write_next() {
        asio::async_write(socket_, asio::buffer(outbox_.front()),
                          [self = shared_from_this()](const beast::error_code& error, std::size_t) {
                              if (error) {
                                  self->close();
                                  return;
                              }
                              self->outbox_bytes_ -= self->outbox_.front().size();
                              self->outbox_.pop_front();
                              if (!self->outbox_.empty()) {
                                  self->write_next();
                              } else if (self->ending_) {
                                  self->close();
                              }
                          });
    }

    void write_raw_and_close(std::string raw) {
        timer_.cancel();
        auto data = std::make_shared<std::string>(std::move(raw));
        asio::async_write(socket_, asio::buffer(*data),
                          [self = shared_from_this(), data](const beast::error_code&, std::size_t) { self->close(); });
    }

    void fail(const beast::error_code& error) {
        if (error == bhttp::error::end_of_stream || error == asio::error::eof || error == asio::error::operation_aborted
            || error == asio::error::connection_reset) {
            close();
        } else if (error == bhttp::error::header_limit) {
            write_raw_and_close(kHeadersTooLarge);
        } else if (error == bhttp::error::body_limit) {
            write_raw_and_close(kPayloadTooLarge);
        } else if (error == bhttp::error::partial_message) {
            close();
        } else {
            write_raw_and_close(kBadRequest);
        }
    }

    std::shared_ptr<Shared> shared_;
    tcp::socket socket_;
    asio::steady_timer timer_;
    beast::flat_buffer buffer_;
    std::optional<bhttp::request_parser<bhttp::string_body>> parser_;
    std::string remote_;
    bool keep_alive_ = true;
    bool head_ = false;
    bool websocket_ = false;
    bool ending_ = false;
    bool closed_ = false;
    std::array<char, kWebSocketChunkBytes> chunk_{};
    std::deque<std::string> outbox_;
    std::size_t outbox_bytes_ = 0;
    std::uint64_t socket_id_ = 0;
    std::optional<WebSocketReader> reader_;
    std::optional<asio::strand<asio::thread_pool::executor_type>> messages_;
};

} // namespace http_server_detail

using http_server_detail::Connection;
using http_server_detail::Shared;

struct HttpServer::Impl {
    std::shared_ptr<Shared> shared;
    tcp::acceptor acceptor;
    std::thread thread;
    std::uint16_t bound = 0;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work;

    explicit Impl(std::shared_ptr<Shared> s) : shared(std::move(s)), acceptor(shared->io) {}

    void accept() {
        acceptor.async_accept([this](const beast::error_code& error, tcp::socket socket) {
            if (error) {
                if (error != asio::error::operation_aborted && !shared->stopping) accept();
                return;
            }
            if (shared->stopping) return;
            std::shared_ptr<Connection> connection;
            {
                std::lock_guard lock(shared->mutex);
                auto& list = shared->connections;
                list.erase(std::remove_if(list.begin(), list.end(), [](const auto& weak) { return weak.expired(); }),
                           list.end());
                if (list.size() >= shared->options.max_connections) {
                    beast::error_code ignored;
                    socket.close(ignored);
                    accept();
                    return;
                }
                connection = std::make_shared<Connection>(shared, std::move(socket));
                list.push_back(connection);
            }
            connection->start();
            accept();
        });
    }

    std::vector<std::shared_ptr<Connection>> live() {
        std::vector<std::shared_ptr<Connection>> out;
        std::lock_guard lock(shared->mutex);
        for (const auto& weak : shared->connections) {
            if (auto connection = weak.lock()) out.push_back(std::move(connection));
        }
        return out;
    }
};

HttpServer::HttpServer(HttpServerOptions options, RequestHandler handler, UpgradeHandler upgrade) {
    auto shared = std::make_shared<Shared>();
    shared->options = std::move(options);
    shared->handler = std::move(handler);
    shared->upgrade = std::move(upgrade);
    shared->pool = std::make_unique<asio::thread_pool>(std::max(1u, shared->options.handler_threads));
    impl_ = std::make_shared<Impl>(std::move(shared));
}

HttpServer::~HttpServer() {
    stop();
    wait();
}

std::uint16_t HttpServer::listen() {
    auto& shared = *impl_->shared;
    beast::error_code error;
    const auto address = asio::ip::make_address(shared.options.host, error);
    if (error) throw std::runtime_error("Revisor cannot listen on host '" + shared.options.host + "'.");
    const tcp::endpoint endpoint(address, shared.options.port);
    impl_->acceptor.open(endpoint.protocol(), error);
    if (!error) impl_->acceptor.set_option(asio::socket_base::reuse_address(true), error);
    if (!error) impl_->acceptor.bind(endpoint, error);
    if (!error) impl_->acceptor.listen(asio::socket_base::max_listen_connections, error);
    if (error) {
        throw std::runtime_error("listen " + error.message() + " " + shared.options.host + ":"
                                 + std::to_string(shared.options.port));
    }
    impl_->bound = impl_->acceptor.local_endpoint().port();
    return impl_->bound;
}

void HttpServer::start() {
    impl_->work.emplace(impl_->shared->io.get_executor());
    impl_->accept();
    impl_->thread = std::thread([impl = impl_]() { impl->shared->io.run(); });
}

void HttpServer::stop() {
    auto impl = impl_;
    if (impl->shared->stopping.exchange(true)) return;
    std::promise<void> done;
    auto finished = done.get_future();
    asio::post(impl->shared->io, [impl, &done]() {
        beast::error_code ignored;
        impl->acceptor.close(ignored);
        for (const auto& connection : impl->live()) connection->shutdown();
        impl->work.reset();
        done.set_value();
    });
    if (impl->thread.joinable()) {
        finished.wait();
    } else {
        impl->shared->io.run();
    }
    impl->shared->io.stop();
    impl->shared->pool->join();
}

void HttpServer::wait() {
    if (impl_->thread.joinable() && impl_->thread.get_id() != std::this_thread::get_id()) impl_->thread.join();
}

void HttpServer::broadcast(const std::string& text) {
    auto impl = impl_;
    auto frame = std::make_shared<std::string>(websocket_frame(text, 0x1));
    asio::post(impl->shared->io, [impl, frame]() {
        for (const auto& connection : impl->live()) {
            if (connection->websocket()) connection->send_frame(*frame);
        }
    });
}

void HttpServer::send(std::uint64_t id, const std::string& text) {
    asio::post(impl_->shared->io, [impl = impl_, id, frame = websocket_frame(text, 0x1)]() mutable {
        for (const auto& connection : impl->live()) {
            if (connection->socket_id() != id) continue;
            connection->send_frame(std::move(frame));
            return;
        }
    });
}

void HttpServer::end(std::uint64_t id) {
    asio::post(impl_->shared->io, [impl = impl_, id]() {
        for (const auto& connection : impl->live())
            if (connection->socket_id() == id) connection->end();
    });
}

std::uint16_t HttpServer::port() const noexcept { return impl_->bound; }

std::size_t HttpServer::websocket_count() const noexcept { return impl_->shared->websockets.load(); }

} // namespace revisor::server
