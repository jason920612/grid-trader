// GridTrader route C - RFC 6455 framing (see ws.hpp).
#include "api/ws.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"

namespace gt::api::ws {
namespace {

constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

bool is_control(std::uint8_t op) noexcept { return (op & 0x8U) != 0; }

}  // namespace

std::string accept_key(std::string_view client_key) {
    const std::string material = std::string(core::text::py_strip(client_key)) + std::string(kGuid);
    const auto digest = core::crypto::sha1_for_websocket(core::crypto::bytes_of(material));
    return core::crypto::base64_encode(digest);
}

bool valid_client_key(std::string_view client_key) noexcept {
    try {
        const auto raw = core::crypto::base64_decode(core::text::py_strip(client_key));
        return raw && raw->size() == 16;
    } catch (...) {
        return false;
    }
}

std::string encode_frame(Opcode op, std::string_view payload) {
    std::string out;
    out.reserve(payload.size() + 10);
    out.push_back(static_cast<char>(0x80U | static_cast<std::uint8_t>(op)));
    const std::size_t n = payload.size();
    if (n < 126) {
        out.push_back(static_cast<char>(n));
    } else if (n <= 0xFFFF) {
        out.push_back(static_cast<char>(126));
        out.push_back(static_cast<char>((n >> 8) & 0xFFU));
        out.push_back(static_cast<char>(n & 0xFFU));
    } else {
        out.push_back(static_cast<char>(127));
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<char>((static_cast<std::uint64_t>(n) >> s) & 0xFFU));
    }
    out.append(payload);
    return out;
}

std::string encode_close(std::uint16_t code, std::string_view reason) {
    std::string payload;
    payload.push_back(static_cast<char>((code >> 8) & 0xFFU));
    payload.push_back(static_cast<char>(code & 0xFFU));
    payload.append(reason.substr(0, 123));
    return encode_frame(Opcode::Close, payload);
}

std::uint16_t close_code_of(std::string_view payload) noexcept {
    if (payload.empty()) return 1005;
    if (payload.size() == 1) return kCloseProtocol;
    return static_cast<std::uint16_t>((static_cast<std::uint8_t>(payload[0]) << 8) | static_cast<std::uint8_t>(payload[1]));
}

void FrameParser::feed(std::string_view bytes) {
    if (error_) return;
    // M4-Fix-2 P2-27: drop the consumed prefix once it is at least half of the buffer.  The shifted tail is then
    // never longer than the bytes dropped (amortized O(1) per byte, even for a 1-byte trickle), and the buffer
    // stays below 2 x (one incomplete frame <= kMaxMessageBytes + 14, plus the latest read): a long-lived
    // connection whose reads end mid-frame can no longer grow it without bound.
    if (pos_ > 0 && pos_ * 2 >= buf_.size()) {
        buf_.erase(0, pos_);
        pos_ = 0;
    }
    buf_.append(bytes);
}

std::optional<Message> FrameParser::next() {
    while (!error_) {
        const std::size_t avail = buf_.size() - pos_;
        if (avail < 2) return std::nullopt;
        const auto* p = reinterpret_cast<const std::uint8_t*>(buf_.data() + pos_);
        const bool fin = (p[0] & 0x80U) != 0;
        const std::uint8_t op = p[0] & 0x0FU;
        const bool masked = (p[1] & 0x80U) != 0;
        std::uint64_t len = p[1] & 0x7FU;
        std::size_t hdr = 2;
        if ((p[0] & 0x70U) != 0 || !masked) {  // RSV bits / unmasked client frame
            error_ = kCloseProtocol;
            return std::nullopt;
        }
        if (len == 126) {
            if (avail < 4) return std::nullopt;
            len = (static_cast<std::uint64_t>(p[2]) << 8) | p[3];
            hdr = 4;
        } else if (len == 127) {
            if (avail < 10) return std::nullopt;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
            hdr = 10;
        }
        const bool known = op == 0x0 || op == 0x1 || op == 0x2 || op == 0x8 || op == 0x9 || op == 0xA;
        if (!known || (is_control(op) && (!fin || len > 125))) {
            error_ = kCloseProtocol;
            return std::nullopt;
        }
        if (len > kMaxMessageBytes || (!is_control(op) && frag_.size() + len > kMaxMessageBytes)) {
            error_ = kCloseTooBig;
            return std::nullopt;
        }
        const std::size_t total = hdr + 4 + static_cast<std::size_t>(len);
        if (avail < total) return std::nullopt;
        const std::uint8_t* mask = p + hdr;
        std::string payload(static_cast<std::size_t>(len), '\0');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>(p[hdr + 4 + i] ^ mask[i % 4]);
        }
        pos_ += total;
        if (is_control(op)) return Message{static_cast<Opcode>(op), std::move(payload)};
        if (op == 0x0) {
            if (!frag_op_) {
                error_ = kCloseProtocol;  // continuation without a started message
                return std::nullopt;
            }
            frag_ += payload;
        } else {
            if (frag_op_) {
                error_ = kCloseProtocol;  // new data frame while a fragmented message is open
                return std::nullopt;
            }
            frag_op_ = static_cast<Opcode>(op);
            frag_ = std::move(payload);
        }
        if (!fin) continue;
        Message m{*frag_op_, std::move(frag_)};
        frag_.clear();
        frag_op_.reset();
        if (m.op == Opcode::Text && !core::text::valid_utf8(m.payload)) {
            error_ = kCloseBadUtf8;
            return std::nullopt;
        }
        return m;
    }
    return std::nullopt;
}

}  // namespace gt::api::ws
