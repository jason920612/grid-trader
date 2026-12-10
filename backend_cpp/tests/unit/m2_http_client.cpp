// Tiny blocking HTTP / WebSocket test client (see m2_http_client.hpp).
#include "m2_http_client.hpp"

#include <chrono>
#include <stdexcept>
#include <thread>

#include <asio.hpp>

namespace m2test {

// Generous: under ASan/UBSan (unoptimised) one 120 000-iteration PBKDF2 PIN check takes seconds.
constexpr int kReadTimeoutMs = 120'000;

struct Conn::Impl {
    asio::io_context ioc;
    asio::ip::tcp::socket sock{ioc};
};

Conn::Conn(std::uint16_t port, int rcvbuf_bytes) : impl_(std::make_unique<Impl>()) {
    const asio::ip::tcp::endpoint ep(asio::ip::make_address("127.0.0.1"), port);
    if (rcvbuf_bytes > 0) {
        impl_->sock.open(ep.protocol());
        impl_->sock.set_option(asio::socket_base::receive_buffer_size(rcvbuf_bytes));
    }
    impl_->sock.connect(ep);
    impl_->sock.non_blocking(true);
}

Conn::~Conn() {
    std::error_code ec;
    impl_->sock.close(ec);
}

void Conn::send(const std::string& bytes) {
    std::size_t off = 0;
    while (off < bytes.size()) {
        std::error_code ec;
        const std::size_t n = impl_->sock.write_some(asio::buffer(bytes.data() + off, bytes.size() - off), ec);
        if (ec == asio::error::would_block) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (ec) throw std::runtime_error("send: " + ec.message());
        off += n;
    }
}

void Conn::send_slowly(const std::string& bytes, std::size_t chunk) {
    for (std::size_t off = 0; off < bytes.size(); off += chunk) {
        send(bytes.substr(off, chunk));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

std::string Conn::read_some(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char tmp[16384];
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        const std::size_t n = impl_->sock.read_some(asio::buffer(tmp), ec);
        if (ec == asio::error::would_block) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (ec) throw std::runtime_error("eof");
        return std::string(tmp, n);
    }
    throw std::runtime_error("timeout");
}

Resp Conn::read_response() {
    for (;;) {
        const auto end = buf_.find("\r\n\r\n");
        if (end != std::string::npos) {
            Resp r;
            const std::string head = buf_.substr(0, end);
            r.status = std::stoi(head.substr(9, 3));
            std::size_t pos = head.find("\r\n");
            while (pos != std::string::npos) {
                const std::size_t next = head.find("\r\n", pos + 2);
                const std::string line = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
                const auto colon = line.find(':');
                if (colon != std::string::npos) {
                    std::string name = line.substr(0, colon);
                    for (auto& c : name) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
                    std::string value = line.substr(colon + 1);
                    while (!value.empty() && value.front() == ' ') value.erase(0, 1);
                    r.headers[name] = value;
                }
                pos = next;
            }
            std::size_t len = 0;
            if (r.headers.count("content-length") != 0) len = std::stoul(r.headers["content-length"]);
            if (r.status == 101) len = 0;
            while (buf_.size() < end + 4 + len) buf_ += read_some(kReadTimeoutMs);
            r.body = buf_.substr(end + 4, len);
            buf_.erase(0, end + 4 + len);
            return r;
        }
        buf_ += read_some(kReadTimeoutMs);
    }
}

bool Conn::closed_by_peer(int timeout_ms) {
    try {
        for (;;) buf_ += read_some(timeout_ms);
    } catch (const std::runtime_error& e) {
        return std::string(e.what()) == "eof";
    }
}

void Conn::ws_send(std::uint8_t opcode, const std::string& payload) {
    std::string f;
    f.push_back(static_cast<char>(0x80U | opcode));
    const std::uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    if (payload.size() < 126) {
        f.push_back(static_cast<char>(0x80U | payload.size()));
    } else {
        f.push_back(static_cast<char>(0x80U | 126U));
        f.push_back(static_cast<char>((payload.size() >> 8) & 0xFFU));
        f.push_back(static_cast<char>(payload.size() & 0xFFU));
    }
    for (const auto m : mask) f.push_back(static_cast<char>(m));
    for (std::size_t i = 0; i < payload.size(); ++i) f.push_back(static_cast<char>(payload[i] ^ static_cast<char>(mask[i % 4])));
    send(f);
}

std::optional<std::pair<std::uint8_t, std::string>> Conn::ws_read(int timeout_ms) {
    try {
        for (;;) {
            if (buf_.size() >= 2) {
                const auto b0 = static_cast<std::uint8_t>(buf_[0]);
                std::size_t len = static_cast<std::uint8_t>(buf_[1]) & 0x7FU;
                std::size_t hdr = 2;
                if (len == 126 && buf_.size() >= 4) {
                    len = (static_cast<std::size_t>(static_cast<std::uint8_t>(buf_[2])) << 8) | static_cast<std::uint8_t>(buf_[3]);
                    hdr = 4;
                }
                if (buf_.size() >= hdr + len && !(len == 126 && hdr == 2)) {
                    auto out = std::make_pair(static_cast<std::uint8_t>(b0 & 0x0FU), buf_.substr(hdr, len));
                    buf_.erase(0, hdr + len);
                    return out;
                }
            }
            buf_ += read_some(timeout_ms);
        }
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }
}

std::string build_request(const std::string& method, const std::string& target, const Headers& headers,
                          const std::string& body) {
    std::string r = method + " " + target + " HTTP/1.1\r\n";
    bool host = false;
    for (const auto& [k, v] : headers) {
        r += k + ": " + v + "\r\n";
        host = host || k == "Host";
    }
    if (!host) r += "Host: 127.0.0.1:8001\r\n";
    if (!body.empty() || method == "POST") r += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    return r + "\r\n" + body;
}

Resp request(std::uint16_t port, const std::string& method, const std::string& target, const Headers& headers,
             const std::string& body) {
    Conn c(port);
    c.send(build_request(method, target, headers, body));
    return c.read_response();
}

std::string ws_handshake(const std::string& target, const Headers& extra) {
    Headers h = {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}, {"Sec-WebSocket-Version", "13"},
                 {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}};
    for (const auto& e : extra) h.push_back(e);
    return build_request("GET", target, h);
}

}  // namespace m2test
