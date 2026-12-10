// GridTrader route C - minimal RFC 6455 WebSocket server side (shares the HTTP port; upgrade on GET /ws).
//
//   handshake   Sec-WebSocket-Version: 13, Upgrade: websocket, Connection: upgrade, a base64 16-byte key;
//               Sec-WebSocket-Accept = base64(SHA-1(key + 258EAFA5-E914-47DA-95CA-C5AB0DC85B11)).
//   frames      client frames MUST be masked, RSV bits 0, control frames <= 125 bytes and FIN, text fragments
//               re-assembled (continuation), messages <= 64 KiB, text must be valid UTF-8.  Server frames unmasked.
//   close codes 1000 normal, 1001 going away, 1002 protocol error, 1003 unsupported data, 1007 bad UTF-8,
//               1008 policy, 1009 too big, 1013 try again later (settings unavailable), 4401 missing / used /
//               expired ticket, 4403 forbidden Host / Origin / cross-site (backend/main.py websocket_endpoint).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::api::ws {

inline constexpr std::uint16_t kCloseNormal = 1000;
inline constexpr std::uint16_t kCloseGoingAway = 1001;
inline constexpr std::uint16_t kCloseProtocol = 1002;
inline constexpr std::uint16_t kCloseUnsupported = 1003;
inline constexpr std::uint16_t kCloseBadUtf8 = 1007;
inline constexpr std::uint16_t kClosePolicy = 1008;
inline constexpr std::uint16_t kCloseTooBig = 1009;
inline constexpr std::uint16_t kCloseTryAgain = 1013;
inline constexpr std::uint16_t kCloseUnauthorized = 4401;
inline constexpr std::uint16_t kCloseForbidden = 4403;
inline constexpr std::size_t kMaxMessageBytes = 64 * 1024;

enum class Opcode : std::uint8_t { Continuation = 0x0, Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };

std::string accept_key(std::string_view client_key);          // Sec-WebSocket-Accept value
bool valid_client_key(std::string_view client_key) noexcept;  // base64 of exactly 16 bytes

std::string encode_frame(Opcode op, std::string_view payload);  // server -> client (FIN, unmasked)
std::string encode_close(std::uint16_t code, std::string_view reason = {});

struct Message {
    Opcode op{Opcode::Text};  // Text / Binary (re-assembled) or a control opcode
    std::string payload;
};

// Incremental client-frame parser.  feed() appends bytes; next() yields complete messages / control frames in
// order.  After a protocol violation error() returns the close code to send and no further messages are produced.
class FrameParser {
public:
    void feed(std::string_view bytes);
    std::optional<Message> next();
    [[nodiscard]] std::optional<std::uint16_t> error() const noexcept { return error_; }
    [[nodiscard]] std::size_t buffered() const noexcept { return buf_.size() - pos_; }
    // Bytes held in the internal buffer, consumed prefix included (M4-Fix-2 P2-27: bounded by one partial frame
    // plus the latest feed).
    [[nodiscard]] std::size_t stored() const noexcept { return buf_.size(); }

private:
    std::string buf_;
    std::size_t pos_{0};
    std::optional<Opcode> frag_op_;
    std::string frag_;
    std::optional<std::uint16_t> error_;
};

// Close code carried by a client close payload (1005 "no status" when empty, 1002 when malformed).
std::uint16_t close_code_of(std::string_view payload) noexcept;

}  // namespace gt::api::ws
