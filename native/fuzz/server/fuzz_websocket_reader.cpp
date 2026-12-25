// Domain: ui-http-boundary
// @spec SPEC-NATIVE-FUZZ
// The bytes a page sends over its WebSocket.
//
// Input: the first byte is the size of the pieces the rest arrives in (0 = all at once).
// Property: the messages, and whether the connection is refused, do not depend on the pieces.
#include <utility>
#include <vector>

#include "fuzz_support.hpp"
#include "server/websocket_reader.hpp"

namespace {

using revisor::server::WebSocketReader;

constexpr std::size_t kMaxBytes = 4096;

struct Reading {
    std::vector<std::pair<unsigned, std::string>> messages;
    bool failed = false;
    bool operator==(const Reading&) const = default;
};

Reading read_in_pieces(std::string_view bytes, std::size_t piece) {
    WebSocketReader reader(kMaxBytes);
    Reading reading;
    while (!bytes.empty() && !reader.failed()) {
        const std::string_view part = bytes.substr(0, piece);
        bytes.remove_prefix(part.size());
        reader.append(part);
        while (auto message = reader.next()) {
            revisor::fuzz::require(message->payload.size() <= kMaxBytes, "a message stays within the limit");
            reading.messages.emplace_back(message->opcode, std::move(message->payload));
        }
    }
    reading.failed = reader.failed();
    return reading;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2) return 0;
    const std::string input = revisor::fuzz::text_of(data + 1, size - 1);
    const std::size_t piece = data[0] == 0 ? input.size() : data[0];
    revisor::fuzz::require(read_in_pieces(input, piece) == read_in_pieces(input, input.size()), "the pieces do not change the messages");
    return 0;
}
