// In-process Asio loopback mock Shioaji v1.8.1 HTTP + SSE server and fixtures for native transport tests.
#pragma once

#include "broker/shioaji_common.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/streambuf.hpp>
#include <asio/write.hpp>

namespace gt::native_test {

using gt::feeds::FeedJson;

struct RecordedRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;  // lowercase keys
    std::string body;
};

struct MockResponse {
    int status{200};
    std::string body{"{}"};
    bool send_instance_header{true};
    std::string instance_override;
    int delay_ms{0};

    MockResponse() = default;
    MockResponse(int s, std::string b, bool send_inst = true, std::string inst_ov = {}, int delay = 0)
        : status(s), body(std::move(b)), send_instance_header(send_inst), instance_override(std::move(inst_ov)),
          delay_ms(delay) {}
};

class MockShioajiV181Server {
public:
    MockShioajiV181Server() : acc_(io_) {
        acc_.open(asio::ip::tcp::v4());
        acc_.set_option(asio::socket_base::reuse_address(true));
        acc_.bind(asio::ip::tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
        port_ = acc_.local_endpoint().port();
        acc_.listen();
        start_accept();
        accept_thread_ = std::thread([this]() { io_.run(); });
    }

    ~MockShioajiV181Server() { stop(); }

    void stop() {
        if (stopping_.exchange(true)) return;
        asio::post(io_, [this]() {
            asio::error_code ec;
            acc_.close(ec);
        });
        io_.stop();
        {
            const std::lock_guard<std::mutex> lk(sse_mu_);
            sse_cv_.notify_all();
            asio::error_code ec;
            for (auto& sock : sse_sockets_) {
                if (sock) {
                    sock->shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                    sock->close(ec);
                }
            }
        }
        if (accept_thread_.joinable()) accept_thread_.join();
        std::vector<std::thread> workers;
        {
            const std::lock_guard<std::mutex> lk(workers_mu_);
            workers.swap(workers_);
        }
        for (auto& t : workers) {
            if (t.joinable()) t.join();
        }
    }

    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }

    void push_sse(const std::string& event_name, const std::string& data_json) {
        const std::string frame = "event: " + event_name + "\ndata: " + data_json + "\n\n";
        const std::lock_guard<std::mutex> lk(sse_mu_);
        sse_queue_.push_back(frame);
        sse_cv_.notify_all();
    }

    bool wait_sse_clients(std::size_t min_clients, int timeout_ms = 5'000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::mutex> lk(sse_mu_);
        return sse_cv_.wait_until(lk, deadline, [&]() { return sse_connected_count_ >= min_clients; });
    }

    std::vector<RecordedRequest> recorded() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return recorded_;
    }

    void clear_recorded() {
        const std::lock_guard<std::mutex> lk(mu_);
        recorded_.clear();
    }

    void set_handler(std::function<MockResponse(const RecordedRequest&)> fn) {
        const std::lock_guard<std::mutex> lk(mu_);
        handler_ = std::move(fn);
    }

    void set_instance_id(std::string id) {
        const std::lock_guard<std::mutex> lk(mu_);
        instance_id_ = std::move(id);
    }

    std::string instance_id() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return instance_id_;
    }

private:
    void start_accept() {
        auto sock = std::make_shared<asio::ip::tcp::socket>(io_);
        acc_.async_accept(*sock, [this, sock](const asio::error_code& ec) {
            if (ec || stopping_.load()) return;
            {
                const std::lock_guard<std::mutex> lk(workers_mu_);
                workers_.emplace_back([this, sock]() { handle_client(sock); });
            }
            start_accept();
        });
    }

    void handle_client(std::shared_ptr<asio::ip::tcp::socket> sock) {
        try {
            asio::streambuf buf;
            asio::error_code ec;
            asio::read_until(*sock, buf, "\r\n\r\n", ec);
            if (ec) return;
            std::istream is(&buf);
            std::string req_line;
            std::getline(is, req_line);
            if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
            std::istringstream rl(req_line);
            RecordedRequest rec;
            std::string http_ver;
            rl >> rec.method >> rec.path >> http_ver;

            std::size_t content_length = 0;
            std::string hline;
            while (std::getline(is, hline)) {
                if (!hline.empty() && hline.back() == '\r') hline.pop_back();
                if (hline.empty()) break;
                const std::size_t col = hline.find(':');
                if (col == std::string::npos) continue;
                std::string k = gt::core::text::ascii_lower(gt::core::text::py_strip(hline.substr(0, col)));
                std::string v = std::string(gt::core::text::py_strip(hline.substr(col + 1)));
                if (k == "content-length") content_length = static_cast<std::size_t>(std::stoull(v));
                rec.headers[std::move(k)] = std::move(v);
            }
            if (content_length > 0) {
                rec.body.resize(content_length);
                const std::size_t already = std::min(content_length, buf.size());
                if (already > 0) is.read(rec.body.data(), static_cast<std::streamsize>(already));
                if (already < content_length) {
                    asio::read(*sock, asio::buffer(rec.body.data() + already, content_length - already), ec);
                    if (ec) return;
                }
            }
            {
                const std::lock_guard<std::mutex> lk(mu_);
                recorded_.push_back(rec);
            }
            if (rec.method == "GET" && rec.path == "/api/v1/stream/data") {
                handle_sse_client(sock);
                return;
            }
            std::function<MockResponse(const RecordedRequest&)> fn;
            std::string inst;
            {
                const std::lock_guard<std::mutex> lk(mu_);
                fn = handler_;
                inst = instance_id_;
            }
            MockResponse resp = fn ? fn(rec) : MockResponse{404, R"({"code":404,"message":"not found"})"};
            if (resp.delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(resp.delay_ms));
            const std::string hdr_inst = resp.instance_override.empty() ? inst : resp.instance_override;

            std::ostringstream oss;
            oss << "HTTP/1.1 " << resp.status << " OK\r\n"
                << "Content-Type: application/json\r\n"
                << "Content-Length: " << resp.body.size() << "\r\n"
                << "Connection: close\r\n";
            if (resp.send_instance_header && !hdr_inst.empty()) {
                oss << "X-Shioaji-Instance: " << hdr_inst << "\r\n";
            }
            oss << "\r\n" << resp.body;
            const std::string wire = oss.str();
            asio::write(*sock, asio::buffer(wire), ec);
            sock->shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        } catch (...) {
        }
    }

    void handle_sse_client(std::shared_ptr<asio::ip::tcp::socket> sock) {
        const std::string inst = instance_id();
        const std::string hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nX-Shioaji-Instance: " +
            inst + "\r\n\r\nevent: heartbeat\ndata: {\"type\":\"heartbeat\",\"connection_id\":\"1\"}\n\n";
        asio::error_code ec;
        asio::write(*sock, asio::buffer(hdr), ec);
        if (ec) return;
        std::size_t cursor = 0;
        {
            const std::lock_guard<std::mutex> lk(sse_mu_);
            sse_sockets_.push_back(sock);
            ++sse_connected_count_;
            sse_cv_.notify_all();
        }
        while (!stopping_.load()) {
            std::string next;
            {
                std::unique_lock<std::mutex> lk(sse_mu_);
                sse_cv_.wait_for(lk, std::chrono::milliseconds(50),
                                 [&]() { return stopping_.load() || cursor < sse_queue_.size(); });
                if (stopping_.load()) break;
                if (cursor < sse_queue_.size()) next = sse_queue_[cursor++];
            }
            if (!next.empty()) {
                asio::write(*sock, asio::buffer(next), ec);
                if (ec) break;
            }
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acc_;
    std::uint16_t port_{0};
    std::atomic<bool> stopping_{false};
    std::thread accept_thread_;
    std::mutex workers_mu_;
    std::vector<std::thread> workers_;

    mutable std::mutex mu_;
    std::string instance_id_{"inst-v181-01"};
    std::vector<RecordedRequest> recorded_;
    std::function<MockResponse(const RecordedRequest&)> handler_;

    std::mutex sse_mu_;
    std::condition_variable sse_cv_;
    std::vector<std::string> sse_queue_;
    std::vector<std::shared_ptr<asio::ip::tcp::socket>> sse_sockets_;
    std::size_t sse_connected_count_{0};
};

inline FeedJson default_accounts_json() {
    return FeedJson::array({
        FeedJson{{"account_type", "S"}, {"person_id", "P0001"}, {"broker_id", "9A95"}, {"account_id", "0123456"}, {"signed", true}},
        FeedJson{{"account_type", "H"}, {"person_id", "P0001"}, {"broker_id", "9A95"}, {"account_id", "0123456"}, {"signed", true}},
    });
}

inline FeedJson tw_trade_json(const std::string& id, const std::string& status, int qty, int deal, int cancel,
                              const std::string& seqno = "SQ1", const std::string& ordno = "OR1",
                              const std::string& custom = "GT0001", int status_order_qty = -1) {
    return FeedJson{
        {"contract", {{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2330"}}},
        {"order",
         {{"id", id},
          {"seqno", seqno},
          {"ordno", ordno},
          {"account", {{"account_type", "S"}, {"broker_id", "9A95"}, {"account_id", "0123456"}}},
          {"action", "Buy"},
          {"price", "600.00"},
          {"quantity", qty},
          {"price_type", "LMT"},
          {"time_in_force", "ROD"},
          {"order_lot", "Common"},
          {"order_cond", "Cash"},
          {"custom_field", custom}}},
        {"status",
         {{"id", id},
          {"status", status},
          {"status_code", "00"},
          {"msg", status == "Failed" ? "insufficient_margin_test" : ""},
          {"order_ts", 1797300000},
          {"order_quantity", status_order_qty >= 0 ? status_order_qty : qty},
          {"deal_quantity", deal},
          {"cancel_quantity", cancel},
          {"deals", FeedJson::array()}}},
    };
}

inline FeedJson us_trade_json(const std::string& id, const std::string& status, const std::string& qty, const std::string& deal,
                              const std::string& cancel, const FeedJson& deals = FeedJson::array(),
                              const std::string& ccy = "USD", const std::string& acct_id = "0123456") {
    return FeedJson{
        {"contract", {{"security_type", "STK"}, {"region", "US"}, {"exchange", "NASDAQ"}, {"code", "AAPL"}, {"currency", "USD"}}},
        {"order",
         {{"id", id},
          {"seqno", "USQ1"},
          {"ordno", "UOR1"},
          {"account", {{"account_type", "H"}, {"broker_id", "9A95"}, {"account_id", acct_id}}},
          {"action", "Buy"},
          {"price", "180.25"},
          {"quantity", qty},
          {"price_type", "LMT"},
          {"time_in_force", "DAY"},
          {"currency", ccy},
          {"trade_date", "20261215"}}},
        {"status",
         {{"id", id},
          {"status", status},
          {"status_code", "00"},
          {"msg", status == "Failed" ? "us_rejected_reason" : ""},
          {"order_ts", 1797339600},
          {"order_quantity", qty},
          {"deal_quantity", deal},
          {"cancel_quantity", cancel},
          {"avg_price", "180.250000"},
          {"deals", deals}}},
    };
}

}  // namespace gt::native_test
