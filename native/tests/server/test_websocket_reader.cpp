// Domain: ui-http-boundary
// The frames of a page (server/websocket_reader.hpp): whole messages out of bytes in any pieces, and what ends the connection.
#include "server/websocket_reader.hpp"

#include "lapilli/test/check.hpp"

#include <string>
#include <vector>

using revisor::server::WebSocketReader;

namespace {

/** A masked frame, as a page sends it. */
std::string frame(unsigned opcode, const std::string& payload, bool last = true) {
    std::string out(1, static_cast<char>((last ? 0x80u : 0u) | opcode));
    if (payload.size() < 126) {
        out += static_cast<char>(0x80u | payload.size());
    } else if (payload.size() <= 0xffff) {
        out += static_cast<char>(0x80u | 126u);
        out += static_cast<char>(payload.size() >> 8u);
        out += static_cast<char>(payload.size() & 0xffu);
    } else {
        out += static_cast<char>(0x80u | 127u);
        for (int shift = 56; shift >= 0; shift -= 8) out += static_cast<char>((static_cast<unsigned long long>(payload.size()) >> shift) & 0xffu);
    }
    const std::string mask = "\x01\x02\x03\x04";
    out += mask;
    for (std::size_t i = 0; i < payload.size(); ++i) out += static_cast<char>(payload[i] ^ mask[i % 4]);
    return out;
}

std::vector<std::string> read_all(WebSocketReader& reader) {
    std::vector<std::string> out;
    while (auto message = reader.next()) out.push_back(std::to_string(message->opcode) + ":" + message->payload);
    return out;
}

using Messages = std::vector<std::string>;

} // namespace

LAPILLI_TEST("messages come out whole, whatever pieces the bytes came in") {
    const std::string bytes = frame(0x1, "一つ目") + frame(0x9, "p") + frame(0x1, "") + frame(0x1, std::string(300, 'a'));
    const Messages expected{"1:一つ目", "9:p", "1:", "1:" + std::string(300, 'a')};
    WebSocketReader whole(1000);
    whole.append(bytes);
    LAPILLI_CHECK(read_all(whole) == expected);
    WebSocketReader pieces(1000);
    Messages got;
    for (const char byte : bytes) {
        pieces.append(std::string(1, byte));
        for (std::string& message : read_all(pieces)) got.push_back(std::move(message));
    }
    LAPILLI_CHECK(got == expected && !pieces.failed());
}

LAPILLI_TEST("a message in several frames, with a ping between them") {
    WebSocketReader reader(1000);
    reader.append(frame(0x1, "ab", false) + frame(0x9, "") + frame(0x0, "cd", false) + frame(0x0, "e"));
    LAPILLI_CHECK(read_all(reader) == (Messages{"9:", "1:abcde"}));
}

LAPILLI_TEST("the limit is of the whole message") {
    WebSocketReader fits(70'000);
    fits.append(frame(0x1, std::string(70'000, 'x')));
    LAPILLI_CHECK(read_all(fits).size() == 1);
    WebSocketReader one(100);
    one.append(frame(0x1, std::string(101, 'x')).substr(0, 8)); // the head alone tells
    LAPILLI_CHECK(!one.next() && one.failed());
    WebSocketReader many(100);
    many.append(frame(0x1, std::string(60, 'x'), false) + frame(0x0, std::string(41, 'x')));
    LAPILLI_CHECK(!many.next() && many.failed());
}

LAPILLI_TEST("what breaks the protocol ends the reading") {
    std::string unmasked = "\x81\x02hi";
    std::string reserved = frame(0x1, "a");
    reserved[0] = static_cast<char>(reserved[0] | 0x40);
    const std::vector<std::string> broken{
        unmasked, reserved, frame(0x3, "a"), frame(0xB, ""), frame(0x9, std::string(126, 'p')), frame(0x9, "p", false),
        frame(0x0, "no beginning"), frame(0x1, "a", false) + frame(0x1, "b"),
    };
    for (const std::string& bytes : broken) {
        WebSocketReader reader(1000);
        reader.append(bytes);
        LAPILLI_CHECK(read_all(reader).empty());
        LAPILLI_CHECK(reader.failed());
        reader.append(frame(0x1, "later"));
        LAPILLI_CHECK(!reader.next());
    }
}
