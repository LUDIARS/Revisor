// Domain: ui-http-boundary
// Reads the frames a page sends over its WebSocket (RFC 6455): the bytes come in any pieces, a message comes out whole.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace revisor::server {

/** Not thread-safe. */
class WebSocketReader {
public:
    struct Message {
        /** 0x1 text, 0x2 binary, 0x8 close, 0x9 ping, 0xA pong. */
        unsigned opcode = 0;
        std::string payload;
    };

    /** `max_bytes`: of one message, over all its frames. */
    explicit WebSocketReader(std::size_t max_bytes) : max_bytes_(max_bytes) {}

    void append(std::string_view bytes);
    /** The next whole message; nullopt until more bytes come, or for ever once failed(). */
    std::optional<Message> next();
    /** The bytes break the protocol or a limit: the connection has to end. */
    [[nodiscard]] bool failed() const noexcept { return failed_; }

private:
    struct Head {
        bool last = false;
        unsigned opcode = 0;
        std::size_t payload_at = 0;
        std::size_t payload_size = 0;
    };
    std::optional<Head> head();
    std::optional<Message> fail();

    std::size_t max_bytes_;
    std::string buffer_;
    /** The frames so far of a message in several frames. */
    std::optional<Message> partial_;
    bool failed_ = false;
};

} // namespace revisor::server
