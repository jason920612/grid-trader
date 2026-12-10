// Tiny blocking HTTP / WebSocket test client (standalone Asio) for test_m2_http_ws.cpp.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace m2test {

struct Resp {
    int status{0};
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
    [[nodiscard]] std::string header(const std::string& lower) const {
        const auto it = headers.find(lower);
        return it == headers.end() ? std::string() : it->second;
    }
};

using Headers = std::vector<std::pair<std::string, std::string>>;

class Conn {
public:
    // rcvbuf_bytes > 0: SO_RCVBUF set before connect (a client that "never reads" fills up quickly)
    explicit Conn(std::uint16_t port, int rcvbuf_bytes = 0);
    ~Conn();
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    void send(const std::string& bytes);
    void send_slowly(const std::string& bytes, std::size_t chunk);  // fragmented writes
    Resp read_response();                                           // one HTTP response
    bool closed_by_peer(int timeout_ms = 2000);                     // true when the server closed the socket
    // WebSocket: masked client frame; read one server frame -> {opcode, payload}
    void ws_send(std::uint8_t opcode, const std::string& payload);
    std::optional<std::pair<std::uint8_t, std::string>> ws_read(int timeout_ms = 60000);

private:
    std::string read_some(int timeout_ms);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string buf_;
};

std::string build_request(const std::string& method, const std::string& target, const Headers& headers,
                          const std::string& body = {});
Resp request(std::uint16_t port, const std::string& method, const std::string& target, const Headers& headers = {},
             const std::string& body = {});
std::string ws_handshake(const std::string& target, const Headers& extra = {});

}  // namespace m2test
