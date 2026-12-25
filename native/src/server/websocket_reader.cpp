// Domain: ui-http-boundary
#include "server/websocket_reader.hpp"

#include <cstdint>
#include <utility>

namespace revisor::server {

namespace {

constexpr std::size_t kMaskBytes = 4;
constexpr std::size_t kMaxControlBytes = 125;
constexpr unsigned kContinuation = 0x0;

} // namespace

void WebSocketReader::append(std::string_view bytes) {
    if (!failed_) buffer_.append(bytes);
}

std::optional<WebSocketReader::Message> WebSocketReader::fail() {
    failed_ = true;
    buffer_.clear();
    partial_.reset();
    return std::nullopt;
}

/** The head of the frame at the front; nullopt when it is not whole yet, or when it breaks the protocol. */
std::optional<WebSocketReader::Head> WebSocketReader::head() {
    const auto byte = [this](std::size_t at) { return static_cast<unsigned char>(buffer_[at]); };
    if (buffer_.size() < 2) return std::nullopt;
    Head head;
    head.last = (byte(0) & 0x80u) != 0;
    head.opcode = byte(0) & 0x0fu;
    const bool control = head.opcode >= 0x8;
    const bool known = head.opcode <= 0x2 || (head.opcode >= 0x8 && head.opcode <= 0xA);
    const bool reserved = (byte(0) & 0x70u) != 0;
    const bool masked = (byte(1) & 0x80u) != 0;
    std::uint64_t size = byte(1) & 0x7fu;
    // A page masks every frame, and a control frame is one short frame.
    if (!known || reserved || !masked || (control && (!head.last || size > kMaxControlBytes))) {
        fail();
        return std::nullopt;
    }
    const std::size_t size_bytes = size == 126 ? 2 : size == 127 ? 8 : 0;
    if (buffer_.size() < 2 + size_bytes + kMaskBytes) return std::nullopt;
    if (size_bytes != 0) {
        size = 0;
        for (std::size_t i = 0; i < size_bytes; ++i) size = (size << 8u) | byte(2 + i);
    }
    const std::size_t so_far = partial_ && !control ? partial_->payload.size() : 0;
    if (size > max_bytes_ - so_far) {
        fail();
        return std::nullopt;
    }
    head.payload_at = 2 + size_bytes + kMaskBytes;
    head.payload_size = static_cast<std::size_t>(size);
    return head;
}

std::optional<WebSocketReader::Message> WebSocketReader::next() {
    while (!failed_) {
        const std::optional<Head> frame = head();
        if (!frame || buffer_.size() - frame->payload_at < frame->payload_size) return std::nullopt;
        std::string payload = buffer_.substr(frame->payload_at, frame->payload_size);
        const std::string mask = buffer_.substr(frame->payload_at - kMaskBytes, kMaskBytes);
        for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ mask[i % kMaskBytes]);
        buffer_.erase(0, frame->payload_at + frame->payload_size);

        if (frame->opcode >= 0x8) return Message{frame->opcode, std::move(payload)};
        // A message begins with its opcode and goes on with continuations.
        if ((frame->opcode == kContinuation) != partial_.has_value()) return fail();
        if (!partial_) partial_ = Message{frame->opcode, {}};
        partial_->payload += payload;
        if (frame->last) {
            Message message = std::move(*partial_);
            partial_.reset();
            return message;
        }
    }
    return std::nullopt;
}

} // namespace revisor::server
