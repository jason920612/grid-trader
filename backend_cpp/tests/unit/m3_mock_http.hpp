// Scripted IHttpClient for the M3 offline feed tests: rules match a URL substring (first rule wins, last added
// first), every request is recorded; unmatched URLs answer HTTP 404.  Zero network.
#pragma once

#include "market/feeds/http_client.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace m3test {

class MockHttp final : public gt::feeds::IHttpClient {
public:
    // Runs (outside the lock) at the start of every request: lets a test interleave work at a precise point.
    std::function<void(const std::string& url)> on_request;

    gt::feeds::HttpResult perform(const gt::feeds::HttpRequestSpec& r) override {
        if (on_request) on_request(r.url);
        const std::lock_guard<std::mutex> lock(mu_);
        urls_.push_back(r.url);
        for (auto it = rules_.rbegin(); it != rules_.rend(); ++it) {
            if (r.url.find(it->first) != std::string::npos) return it->second;
        }
        gt::feeds::HttpResult nf;
        nf.outcome = gt::feeds::HttpOutcome::Ok;
        nf.status = 404;
        return nf;
    }
    void on(const std::string& needle, int status, std::string body) {
        gt::feeds::HttpResult r;
        r.outcome = gt::feeds::HttpOutcome::Ok;
        r.status = status;
        r.body = std::move(body);
        const std::lock_guard<std::mutex> lock(mu_);
        rules_.emplace_back(needle, std::move(r));
    }
    void fail(const std::string& needle, gt::feeds::HttpOutcome outcome) {
        gt::feeds::HttpResult r;
        r.outcome = outcome;
        r.error = "scripted failure";
        const std::lock_guard<std::mutex> lock(mu_);
        rules_.emplace_back(needle, std::move(r));
    }
    int count(const std::string& needle) const {
        const std::lock_guard<std::mutex> lock(mu_);
        int n = 0;
        for (const auto& u : urls_) {
            if (u.find(needle) != std::string::npos) ++n;
        }
        return n;
    }
    std::vector<std::string> urls() const {
        const std::lock_guard<std::mutex> lock(mu_);
        return urls_;
    }
    void clear_log() {
        const std::lock_guard<std::mutex> lock(mu_);
        urls_.clear();
    }

private:
    mutable std::mutex mu_;
    std::vector<std::pair<std::string, gt::feeds::HttpResult>> rules_;
    std::vector<std::string> urls_;
};

}  // namespace m3test
