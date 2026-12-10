// M4-C1 Telegram client + notifier against a scripted IHttpClient (zero network): request shape (HTTPS URL, POST, JSON
// body), 200 / permanent 4xx / 429 retry_after (short + long) / read-timeout-not-retried / transport retry schedules,
// strict token redaction, and the bounded non-blocking worker (dedupe, overflow, requeue, expiry, rate limit,
// send_test, enqueue_events, clean stop / destructor join).
#include "doctest_include.hpp"

#include "notify/format.hpp"
#include "notify/telegram.hpp"
#include "notify/telegram_notifier.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace gt;
using namespace std::chrono_literals;
using feeds::HttpOutcome;
using feeds::HttpResult;
using notify::Json;

namespace {

const std::string kToken = "123456789:AAHsecretPartOfTheToken_x-y";
const notify::TelegramCredentials kCreds{kToken, "-100123"};

HttpResult http(int status, std::string body = "{\"ok\":true}") {
    HttpResult r;
    r.outcome = HttpOutcome::Ok;
    r.status = status;
    r.body = std::move(body);
    return r;
}
HttpResult failure(HttpOutcome o, std::string error) {
    HttpResult r;
    r.outcome = o;
    r.error = std::move(error);
    return r;
}

// Scripted IHttpClient: answers the queued steps in order (then HTTP 200), records every request, can throw, and can
// hold a request at a gate so a test controls exactly when the worker is "blocked inside HTTP".
class ScriptHttp final : public feeds::IHttpClient {
public:
    struct Step {
        HttpResult result;
        std::string throw_what;  // non-empty: perform() throws std::runtime_error(throw_what)
    };
    HttpResult perform(const feeds::HttpRequestSpec& r) override {
        Step step{http(200), {}};
        {
            std::unique_lock<std::mutex> lk(mu_);
            requests_.push_back(r);
            ++entered_;
            if (!script_.empty()) {
                step = std::move(script_.front());
                script_.pop_front();
            }
            cv_.notify_all();
            cv_.wait(lk, [this] { return open_; });
        }
        if (!step.throw_what.empty()) throw std::runtime_error(step.throw_what);
        return step.result;
    }
    void push(HttpResult r, int times = 1) {
        const std::lock_guard<std::mutex> lk(mu_);
        for (int i = 0; i < times; ++i) script_.push_back(Step{r, {}});
    }
    void push_throw(std::string what) {
        const std::lock_guard<std::mutex> lk(mu_);
        script_.push_back(Step{http(0), std::move(what)});
    }
    void close_gate() {
        const std::lock_guard<std::mutex> lk(mu_);
        open_ = false;
    }
    void open_gate() {
        {
            const std::lock_guard<std::mutex> lk(mu_);
            open_ = true;
        }
        cv_.notify_all();
    }
    bool wait_entered(int n, std::chrono::milliseconds timeout = 5s) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return entered_ >= n; });
    }
    std::vector<feeds::HttpRequestSpec> requests() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return requests_;
    }
    std::size_t count() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return requests_.size();
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Step> script_;
    std::vector<feeds::HttpRequestSpec> requests_;
    int entered_{0};
    bool open_{true};
};

struct Sleeps {
    std::vector<std::int64_t> ms;
    bool allow{true};
    notify::SleepFn fn() {
        return [this](std::chrono::milliseconds d) {
            ms.push_back(d.count());
            return allow;
        };
    }
};

notify::SendResult send(ScriptHttp& h, Sleeps& s, int attempts = 3, notify::TelegramCredentials c = kCreds) {
    return notify::send_telegram_message_detailed(h, c, "<b>x</b> 台股", s.fn(), attempts);
}

bool leaks_token(const std::string& s) {
    return s.find(kToken) != std::string::npos || s.find("AAHsecretPartOfTheToken") != std::string::npos ||
           s.find("123456789%3A") != std::string::npos;
}

notify::NotifierOptions fast() {
    notify::NotifierOptions o;
    o.min_send_interval = 0ms;
    o.requeue_base = 5ms;
    o.requeue_cap = 20ms;
    o.max_attempts = 1;
    return o;
}

template <class Pred>
bool eventually(Pred p, std::chrono::milliseconds timeout = 5s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return p();
}

}  // namespace

TEST_SUITE("m4c_notify_client") {
    TEST_CASE("request shape: HTTPS sendMessage POST with the JSON body; 200 -> ok, one request, no sleep") {
        ScriptHttp h;
        Sleeps s;
        const auto r = send(h, s);
        CHECK(r.ok);
        CHECK(r.message == "Telegram 通知發送成功");
        CHECK_FALSE(r.retryable);
        REQUIRE(h.count() == 1);
        const auto req = h.requests()[0];
        CHECK(req.method == "POST");
        CHECK(req.url == "https://api.telegram.org/bot" + kToken + "/sendMessage");
        CHECK(feeds::url_scheme_allowed(req.url, false));
        CHECK(req.connect_timeout_ms == 3000);
        CHECK(req.total_timeout_ms == 9000);
        CHECK(req.headers == std::vector<std::pair<std::string, std::string>>{{"Content-Type", "application/json"}});
        const Json body = Json::parse(req.body);
        CHECK(body.dump() == Json{{"chat_id", "-100123"}, {"text", "<b>x</b> 台股"}, {"parse_mode", "HTML"},
                                  {"disable_web_page_preview", true}}.dump());
        CHECK(s.ms.empty());
    }

    TEST_CASE("missing token / chat id: Python text, not retryable, no request") {
        ScriptHttp h;
        Sleeps s;
        for (const auto& c : {notify::TelegramCredentials{"", "1"}, notify::TelegramCredentials{"t", "  "},
                              notify::TelegramCredentials{" \t", ""}}) {
            const auto r = send(h, s, 3, c);
            CHECK_FALSE(r.ok);
            CHECK_FALSE(r.retryable);
            CHECK(r.message == "尚未設定 Telegram Bot Token 或 Chat ID");
            CHECK_FALSE(notify::credentials_configured(c));
        }
        CHECK(h.count() == 0);
        CHECK(notify::credentials_configured(kCreds));
    }

    TEST_CASE("400 / 401 / 403 / 404 are permanent: one request, never retried, body[:160] in the message") {
        for (const int status : {400, 401, 403, 404}) {
            ScriptHttp h;
            Sleeps s;
            h.push(http(status, "{\"ok\":false,\"description\":\"Bad Request: chat not found\"}"));
            const auto r = send(h, s);
            CHECK_FALSE(r.ok);
            CHECK_FALSE(r.retryable);
            CHECK(r.retry_after_ms == 0);
            CHECK(r.message == "Telegram API 回傳 " + std::to_string(status) +
                                   ": {\"ok\":false,\"description\":\"Bad Request: chat not found\"}");
            CHECK(h.count() == 1);
            CHECK(s.ms.empty());
        }
        ScriptHttp h;
        Sleeps s;
        std::string long_body;
        for (int i = 0; i < 200; ++i) long_body += "台";  // resp.text[:160] counts code points, not bytes
        h.push(http(400, long_body));
        const auto r = send(h, s);
        CHECK(r.message == "Telegram API 回傳 400: " + long_body.substr(0, 3 * 160));
        h.push(http(400, std::string(200, 'a') + "台"));
        CHECK(send(h, s).message == "Telegram API 回傳 400: " + std::string(160, 'a'));
    }

    TEST_CASE("429: short retry_after is slept then retried; a long one returns at once for the worker (cap 120 s)") {
        ScriptHttp h;
        Sleeps s;
        h.push(http(429, "{\"ok\":false,\"parameters\":{\"retry_after\":3}}"));
        auto r = send(h, s);
        CHECK(r.ok);
        CHECK(s.ms == std::vector<std::int64_t>{3000});
        CHECK(h.count() == 2);

        ScriptHttp h2;
        Sleeps s2;
        h2.push(http(429, "{\"parameters\":{\"retry_after\":30}}"));
        r = send(h2, s2);
        CHECK_FALSE(r.ok);
        CHECK(r.retryable);
        CHECK(r.retry_after_ms == 30000);
        CHECK(r.message == "Telegram API 回傳 429: {\"parameters\":{\"retry_after\":30}}");
        CHECK(h2.count() == 1);
        CHECK(s2.ms.empty());
        h2.push(http(429, "{\"parameters\":{\"retry_after\":500}}"));
        CHECK(send(h2, s2).retry_after_ms == 120000);

        ScriptHttp h3;
        Sleeps s3;
        h3.push(http(429, "{\"parameters\":{\"retry_after\":2}}"), 3);
        r = send(h3, s3);
        CHECK_FALSE(r.ok);
        CHECK(r.retryable);
        CHECK(r.retry_after_ms == 2000);
        CHECK(s3.ms == std::vector<std::int64_t>{2000, 2000});
        CHECK(h3.count() == 3);

        ScriptHttp h4;  // unparsable 429 body -> exponential back-off
        Sleeps s4;
        h4.push(http(429, "not json"), 3);
        r = send(h4, s4);
        CHECK(r.retry_after_ms == 0);
        CHECK(s4.ms == std::vector<std::int64_t>{800, 1600});
    }

    TEST_CASE("5xx retries with 0.8 s * 2^attempt (<= 5 s); transport errors retry (<= 3 s); then retryable") {
        ScriptHttp h;
        Sleeps s;
        h.push(http(502, "bad gateway"), 5);
        auto r = send(h, s, 5);
        CHECK_FALSE(r.ok);
        CHECK(r.retryable);
        CHECK(r.message == "Telegram API 回傳 502: bad gateway");
        CHECK(s.ms == std::vector<std::int64_t>{800, 1600, 3200, 5000});
        CHECK(h.count() == 5);

        ScriptHttp h2;
        Sleeps s2;
        h2.push(failure(HttpOutcome::Transport, "Could not resolve host: api.telegram.org"), 5);
        r = send(h2, s2, 5);
        CHECK(r.retryable);
        CHECK(r.message == "Telegram 發送異常：Could not resolve host: api.telegram.org");
        CHECK(s2.ms == std::vector<std::int64_t>{800, 1600, 3000, 3000});

        ScriptHttp h3;  // transport error then success
        Sleeps s3;
        h3.push(failure(HttpOutcome::Transport, "reset"));
        h3.push_throw("socket exploded");
        CHECK(send(h3, s3).ok);
        CHECK(h3.count() == 3);

        ScriptHttp h4;  // an interrupted back-off (shutdown) stops the loop
        Sleeps s4;
        s4.allow = false;
        h4.push(http(500, "x"), 3);
        r = send(h4, s4);
        CHECK(h4.count() == 1);
        CHECK(r.retryable);
    }

    TEST_CASE("a read timeout is never retried; a resolve / connect-phase timeout is") {
        ScriptHttp h;
        Sleeps s;
        h.push(failure(HttpOutcome::Timeout, "Operation timed out after 9001 milliseconds with 0 bytes received"));
        auto r = send(h, s);
        CHECK_FALSE(r.ok);
        CHECK_FALSE(r.retryable);
        CHECK(r.message == "Telegram 讀取回應逾時（避免重複通知已中止重試）：Operation timed out after 9001 milliseconds with 0 bytes received");
        CHECK(h.count() == 1);
        ScriptHttp h2;
        Sleeps s2;
        h2.push(failure(HttpOutcome::Timeout, "Connection timed out after 3001 milliseconds"));
        r = send(h2, s2);
        CHECK(r.ok);
        CHECK(h2.count() == 2);
        CHECK(s2.ms == std::vector<std::int64_t>{800});
    }

    TEST_CASE("strict token redaction: echoed bodies, transport errors and exception texts never carry the token") {
        const std::string url = "https://api.telegram.org/bot" + kToken + "/sendMessage";
        ScriptHttp h;
        Sleeps s;
        h.push(http(404, std::string(140, '.') + "bot" + kToken + " / 123456789%3AAAHsecretPartOfTheToken_x-y / " + kToken));
        auto r = send(h, s);
        CHECK_FALSE(leaks_token(r.message));
        CHECK(r.message.find("[REDACTED]") != std::string::npos);
        h.push(http(500, "{\"secret\":\"AAHsecretPartOfTheToken_x-y\"}"), 3);
        r = send(h, s);
        CHECK_FALSE(leaks_token(r.message));
        h.push(failure(HttpOutcome::Transport, "URL rejected: " + url), 3);
        r = send(h, s);
        CHECK(r.message == "Telegram 發送異常：URL rejected: https://api.telegram.org/bot[REDACTED]/sendMessage");
        h.push(failure(HttpOutcome::Timeout, "Operation timed out on " + url));
        CHECK_FALSE(leaks_token(send(h, s).message));
        h.push_throw("boom " + url);
        h.push_throw("boom " + url);
        h.push_throw("boom " + url);
        r = send(h, s);
        CHECK(r.message == "Telegram 發送異常：boom https://api.telegram.org/bot[REDACTED]/sendMessage");
        CHECK(notify::redact_token("a 123456789%3aAAHsecretPartOfTheToken_x-y b", kToken) == "a [REDACTED] b");
        CHECK(notify::redact_token("nothing", "") == "nothing");
        // a token that would alter the URL is %-encoded into the path (and still redacted)
        ScriptHttp h2;
        Sleeps s2;
        (void)send(h2, s2, 1, notify::TelegramCredentials{"1:a/../x?y#", "c"});
        CHECK(h2.requests()[0].url == "https://api.telegram.org/bot1:a%2F..%2Fx%3Fy%23/sendMessage");
    }
}

TEST_SUITE("m4c_notify_worker") {
    TEST_CASE("enqueue_html delivers asynchronously; identical HTML within the window is deduped") {
        auto h = std::make_shared<ScriptHttp>();
        auto o = fast();
        o.dedupe_window = 300ms;
        notify::TelegramNotifier n(h, [] { return kCreds; }, o);
        CHECK(n.running());
        CHECK(n.enqueue_html("<b>A</b>"));
        CHECK_FALSE(n.enqueue_html("<b>A</b>"));
        CHECK(n.enqueue_html("<b>B</b>"));
        CHECK_FALSE(n.enqueue_html(""));
        REQUIRE(n.wait_idle(5s));
        auto st = n.stats();
        CHECK(st.sent == 2);
        CHECK(st.deduped == 1);
        CHECK(st.enqueued == 2);
        REQUIRE(h->count() == 2);
        CHECK(Json::parse(h->requests()[0].body)["text"] == "<b>A</b>");
        std::this_thread::sleep_for(350ms);  // window elapsed -> the same alert goes out again
        CHECK(n.enqueue_html("<b>A</b>"));
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().sent == 3);
    }

    TEST_CASE("not configured: dropped on enqueue (no queueing) and at send time; a throwing provider is unconfigured") {
        auto h = std::make_shared<ScriptHttp>();
        std::atomic<int> mode{0};
        notify::TelegramNotifier n(h, [&mode]() -> notify::TelegramCredentials {
            if (mode.load() == 2) throw std::runtime_error("settings db locked");
            return mode.load() == 0 ? notify::TelegramCredentials{"", ""} : kCreds;
        }, fast());
        CHECK_FALSE(n.enqueue_html("x"));
        CHECK(n.pending() == 0);
        mode = 2;
        CHECK_FALSE(n.enqueue_html("y"));
        CHECK(n.stats().dropped_unconfigured == 2);
        h->close_gate();
        mode = 1;
        CHECK(n.enqueue_html("first"));
        REQUIRE(h->wait_entered(1));
        CHECK(n.enqueue_html("second"));
        mode = 0;  // token cleared while "second" waits in the queue
        h->open_gate();
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().sent == 1);
        CHECK(n.stats().dropped_unconfigured == 3);
        CHECK(h->count() == 1);
    }

    TEST_CASE("bounded queue: while the worker is blocked exactly `capacity` alerts are accepted, the rest dropped") {
        auto h = std::make_shared<ScriptHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->close_gate();
        CHECK(n.enqueue_html("m-0"));
        REQUIRE(h->wait_entered(1));  // the worker holds m-0 inside HTTP
        int accepted = 0;
        for (int i = 1; i <= 250; ++i) accepted += n.enqueue_html("m-" + std::to_string(i)) ? 1 : 0;
        CHECK(accepted == 200);
        CHECK(n.pending() == 200);
        CHECK(n.stats().dropped_full == 50);
        h->open_gate();
        REQUIRE(n.wait_idle(10s));
        CHECK(n.stats().sent == 201);
        CHECK(h->count() == 201);
    }

    TEST_CASE("retryable failures are requeued with back-off and delivered; permanent ones are dropped as failed") {
        auto h = std::make_shared<ScriptHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->push(http(500, "x"), 2);
        h->push(http(429, "{\"parameters\":{\"retry_after\":0}}"));
        CHECK(n.enqueue_html("retry me"));
        REQUIRE(eventually([&] { return n.stats().sent == 1; }));
        auto st = n.stats();
        CHECK(st.requeued == 3);
        CHECK(h->count() == 4);
        h->push(http(403, "forbidden"));
        CHECK(n.enqueue_html("permanent"));
        REQUIRE(eventually([&] { return n.stats().failed == 1; }));
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().requeued == 3);
        CHECK(h->count() == 5);
    }

    TEST_CASE("a retryable alert older than the retry window expires; retry_after delays the requeue") {
        auto h = std::make_shared<ScriptHttp>();
        auto o = fast();
        o.max_retry_age = 60ms;
        notify::TelegramNotifier n(h, [] { return kCreds; }, o);
        h->push(failure(HttpOutcome::Transport, "down"), 1000);
        CHECK(n.enqueue_html("outage"));
        REQUIRE(eventually([&] { return n.stats().expired == 1; }));
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().sent == 0);
        CHECK(n.stats().requeued >= 2);

        auto h2 = std::make_shared<ScriptHttp>();
        notify::TelegramNotifier n2(h2, [] { return kCreds; }, fast());
        h2->push(http(429, "{\"parameters\":{\"retry_after\":6}}"));  // > 5 s: deferred by retry_after itself
        CHECK(n2.enqueue_html("slow down"));
        REQUIRE(eventually([&] { return n2.stats().requeued == 1; }));
        std::this_thread::sleep_for(100ms);
        CHECK(n2.stats().sent == 0);
        CHECK(n2.pending() == 1);
        n2.stop();  // the deferred alert is discarded, not sent
        CHECK(n2.stats().dropped_stopped == 1);
        CHECK(h2->count() == 1);
    }

    TEST_CASE("rate limit: consecutive sends are at least min_send_interval apart") {
        auto h = std::make_shared<ScriptHttp>();
        auto o = fast();
        o.min_send_interval = 120ms;
        notify::TelegramNotifier n(h, [] { return kCreds; }, o);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 3; ++i) CHECK(n.enqueue_html("r" + std::to_string(i)));
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().sent == 3);
        CHECK(std::chrono::steady_clock::now() - t0 >= 240ms);
    }

    TEST_CASE("enqueue_events formats with the account badge, skips _notified / unknown kinds; send_test") {
        auto h = std::make_shared<ScriptHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        const std::vector<engine::EngineEvent> evs{
            {"bot_paused_rejections", Json{{"event", "bot_paused_rejections"}, {"bot_name", "B"}, {"reason", "R"}}},
            {"bot_created", Json{{"event", "bot_created"}}},
            {"market_closure_observed", Json{{"event", "market_closure_observed"}, {"reason", "R"}, {"_notified", true}}}};
        CHECK(n.enqueue_events(evs, core::BrokerType::ShioajiTwLive, "永豐台股實盤") == 1);
        REQUIRE(n.wait_idle(5s));
        REQUIRE(h->count() == 1);
        CHECK(Json::parse(h->requests()[0].body)["text"] ==
              "<b>【🔴 永豐台股實盤】</b>\n<b>[⚠️ 機器人連續拒單進入冷卻]</b> B：R");

        const auto ok = n.send_test(core::BrokerType::Paper, "");
        CHECK(ok.ok);
        CHECK(ok.message == "Telegram 通知發送成功");
        CHECK(Json::parse(h->requests().back().body)["text"] == notify::format_test_message_html(core::BrokerType::Paper, ""));
        h->push(http(401, "{\"description\":\"Unauthorized bot" + kToken + "\"}"));
        const auto bad = n.send_test(core::BrokerType::Paper, "");
        CHECK_FALSE(bad.ok);
        CHECK(bad.message.starts_with("Telegram API 回傳 401: "));
        CHECK_FALSE(leaks_token(bad.message));
        notify::TelegramNotifier none(h, [] { return notify::TelegramCredentials{}; }, fast());
        CHECK(none.send_test(core::BrokerType::Ibkr, "").message == "尚未設定 Telegram Bot Token 或 Chat ID");
    }

    TEST_CASE("logs carry the redacted status only (never the token, URL or HTML)") {
        auto h = std::make_shared<ScriptHttp>();
        auto sink = std::make_shared<core::MemoryLogSink>();
        auto o = fast();
        o.logger = std::make_shared<const core::Logger>(sink, core::LogLevel::Debug);
        notify::TelegramNotifier n(h, [] { return kCreds; }, o);
        h->push(http(400, "echo bot" + kToken));
        h->push(failure(HttpOutcome::Transport, "fail https://api.telegram.org/bot" + kToken + "/sendMessage"));
        CHECK(n.enqueue_html("<b>secret-ish html</b>"));
        CHECK(n.enqueue_html("<b>second</b>"));
        REQUIRE(eventually([&] { return n.stats().failed == 1 && n.stats().sent == 1; }));
        n.stop();
        const auto lines = sink->lines();
        CHECK(lines.size() >= 2);
        for (const auto& l : lines) {
            CHECK_FALSE(leaks_token(l));
            CHECK(l.find("secret-ish") == std::string::npos);
        }
    }

    TEST_CASE("stop(): interrupts the back-off, discards pending alerts, joins; enqueue afterwards is refused") {
        auto h = std::make_shared<ScriptHttp>();
        auto o = fast();
        o.max_attempts = 3;  // 800 ms client back-off after the first failure
        notify::TelegramNotifier n(h, [] { return kCreds; }, o);
        h->push(failure(HttpOutcome::Transport, "down"), 3);
        CHECK(n.enqueue_html("a"));
        REQUIRE(h->wait_entered(1));
        CHECK(n.enqueue_html("b"));
        CHECK(n.enqueue_html("c"));
        std::this_thread::sleep_for(20ms);  // the worker is now inside the 800 ms back-off
        const auto t0 = std::chrono::steady_clock::now();
        n.stop();
        CHECK(std::chrono::steady_clock::now() - t0 < 600ms);
        CHECK_FALSE(n.running());
        CHECK(h->count() == 1);
        const auto st = n.stats();
        CHECK(st.dropped_stopped == 3);  // the interrupted "a" + queued "b", "c"
        CHECK_FALSE(n.enqueue_html("d"));
        CHECK(n.stats().dropped_stopped == 4);
        CHECK(n.wait_idle(10ms));
        n.stop();  // idempotent
    }

    TEST_CASE("stop() while the worker is blocked inside HTTP returns once the request finishes; destructor joins") {
        auto h = std::make_shared<ScriptHttp>();
        {
            notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
            h->close_gate();
            CHECK(n.enqueue_html("in flight"));
            REQUIRE(h->wait_entered(1));
            for (int i = 0; i < 5; ++i) CHECK(n.enqueue_html("p" + std::to_string(i)));
            auto stopper = std::async(std::launch::async, [&n] { n.stop(); });
            CHECK(stopper.wait_for(50ms) == std::future_status::timeout);  // join waits for the HTTP call
            h->open_gate();
            REQUIRE(stopper.wait_for(5s) == std::future_status::ready);
            stopper.get();
            CHECK(n.stats().sent == 1);
            CHECK(n.stats().dropped_stopped == 5);
        }
        {
            // destructor alone (no explicit stop) with queued and deferred alerts: no hang, no leak
            auto h2 = std::make_shared<ScriptHttp>();
            notify::TelegramNotifier n(h2, [] { return kCreds; }, fast());
            h2->push(http(429, "{\"parameters\":{\"retry_after\":60}}"));
            CHECK(n.enqueue_html("deferred"));
            REQUIRE(eventually([&] { return n.stats().requeued == 1; }));
            for (int i = 0; i < 3; ++i) CHECK(n.enqueue_html("q" + std::to_string(i)));
        }
        CHECK_THROWS_AS(notify::TelegramNotifier(nullptr, [] { return kCreds; }), std::invalid_argument);
    }
}
