// GridTrader route C - M4-C2 write-route guard (see write_guard.hpp).
#include "api/write_guard.hpp"

#include "api/dto.hpp"
#include "core/crypto.hpp"
#include "storage/idempotency.hpp"

#include <exception>
#include <future>

namespace gt::api {
namespace {

namespace codec = storage::codec;

std::string replay_kv_key(const std::string& key) { return "#http#" + key; }  // -> kv "idem:#http#{key}"

std::string seconds_text(std::int64_t ms) {
    // f"{eff_timeout:.0f}" (half-even on the exact value)
    const std::int64_t whole = ms / 1000;
    const std::int64_t rem = ms % 1000;
    const bool up = rem > 500 || (rem == 500 && (whole % 2) == 1);
    return std::to_string(whole + (up ? 1 : 0));
}

struct JobState {
    std::mutex mu;
    int phase{0};  // 0 queued, 1 running, 2 cancelled before start, 3 finished
    bool caller_timed_out{false};
    bool delivered{false};
    std::optional<Json> result;
};

struct RunOutcome {
    bool skipped{false};
    std::optional<Json> res;
    std::exception_ptr err;
};

[[noreturn]] void rethrow_broken(const std::future_error&, core::BrokerType account) {
    throw HttpError(503, "帳號 " + std::string(core::to_string(account)) + " 交易執行緒已停止，請稍後重試");
}

}  // namespace

// ---------------------------------------------------------------------------------------------------- slots
WriteGuard::Slot::Slot(WriteGuard& g, core::BrokerType account, std::optional<std::string> key)
    : g_(g), account_(account), key_(std::move(key)) {}

WriteGuard::Slot::~Slot() {
    const std::lock_guard<std::mutex> lock(g_.mu_);
    auto& n = g_.inflight_[account_];
    n = n > 0 ? n - 1 : 0;
    if (key_) g_.keys_.erase({account_, *key_});
}

std::shared_ptr<WriteGuard::Slot> WriteGuard::acquire(core::BrokerType account, const std::optional<std::string>& key) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (key && keys_.count({account, *key}) != 0) {
        throw HttpError(409, "相同請求（X-Idempotency-Key）仍在處理中，請先檢查歷史委託紀錄，切勿重複送單");
    }
    int& n = inflight_[account];
    if (n >= kMaxInflightPerAccount) {
        throw HttpError(503,
                        "帳號 " + std::string(core::to_string(account)) +
                            " 寫入佇列忙碌或券商連線異常（不影響其他帳號），請先檢查委託狀態後再操作",
                        {Header{"retry-after", "1"}});
    }
    ++n;
    if (key) keys_.insert({account, *key});
    return std::make_shared<Slot>(*this, account, key);
}

int WriteGuard::inflight(core::BrokerType account) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = inflight_.find(account);
    return it == inflight_.end() ? 0 : it->second;
}

// ------------------------------------------------------------------------------------------------------ run
Json WriteGuard::run(engine::AccountActor& actor, core::BrokerType account, const MutationOptions& opts, StrandFn fn) {
    auto slot = acquire(account, opts.idempotency_key);
    auto st = std::make_shared<JobState>();
    auto out = std::make_shared<RunOutcome>();
    auto prom = std::make_shared<std::promise<Json>>();
    std::future<Json> fut = prom->get_future();
    auto on_late = opts.on_late;
    // Wake the caller strictly in post_async_then AFTER AccountActor::after_command() republishes the incremented
    // AccountSnapshot version so immediate follow-up GET /api/dashboard calls can never observe a stale snapshot version.
    // Move `slot` and `prom` solely into the completion handler so: (a) Slot::~Slot() releases inflight/key BEFORE the
    // caller wakes (preventing spurious 409/503 on immediate retries), and (b) quiescing the actor breaks `prom` at once.
    actor.post_async_then(
        [st, out, fn = std::move(fn)](engine::EngineContext& ctx, engine::OrderGateway& gw) mutable {
            {
                const std::lock_guard<std::mutex> lock(st->mu);
                if (st->phase == 2) {  // the caller already gave up: never touch the broker / ledger
                    out->skipped = true;
                    return;
                }
                st->phase = 1;
            }
            try {
                out->res = fn(ctx, gw);
            } catch (...) {
                out->err = std::current_exception();
            }
        },
        [st, out, slot = std::move(slot), prom = std::move(prom), on_late]() mutable {
            if (out->skipped) {
                slot.reset();
                return;
            }
            bool deliver = false;
            {
                const std::lock_guard<std::mutex> lock(st->mu);
                st->phase = 3;
                if (out->res) st->result = *out->res;
                if (st->caller_timed_out && !st->delivered && out->res) {
                    st->delivered = true;
                    deliver = true;
                }
            }
            slot.reset();  // release write slot & idempotency key BEFORE waking caller or invoking on_late
            if (out->err) {
                prom->set_exception(out->err);
            } else if (out->res) {
                prom->set_value(*out->res);
            } else {
                prom->set_value(Json());
            }
            if (deliver && on_late) {
                try {
                    on_late(*out->res);
                } catch (...) {
                }
            }
        });
    const std::int64_t timeout = opts.timeout_ms > 0 ? opts.timeout_ms : default_timeout_ms_;
    if (fut.wait_for(std::chrono::milliseconds(timeout)) == std::future_status::ready) {
        try {
            return fut.get();
        } catch (const std::future_error& e) {
            rethrow_broken(e, account);
        }
    }
    bool deliver_here = false;
    std::optional<Json> late;
    {
        const std::lock_guard<std::mutex> lock(st->mu);
        if (st->phase == 0) st->phase = 2;
        st->caller_timed_out = true;
        if (st->phase == 3 && !st->delivered && st->result) {
            st->delivered = true;
            deliver_here = true;
            late = st->result;
        }
    }
    if (deliver_here && opts.on_late) {
        try {
            opts.on_late(*late);
        } catch (...) {
        }
    }
    const std::string aid(core::to_string(account));
    if (opts.unknown_outcome_on_timeout) {
        throw HttpError(504,
                        "帳號 " + aid + " 送單／操作逾時（" + seconds_text(timeout) + "s）：結果不明，切勿盲目重複送單！" +
                            (dto::is_live_account(account) ? "請先檢查歷史委託紀錄與永豐大戶投 App 確認狀態" : "請先檢查歷史委託紀錄確認狀態"),
                        {Header{"X-Order-Outcome", "unknown"}});
    }
    throw HttpError(504, "帳號 " + aid + " 操作逾時（" + seconds_text(timeout) + "s），請先重新整理確認目前狀態");
}

Json run_read(engine::AccountActor& actor, core::BrokerType account, StrandFn fn, std::int64_t timeout_ms) {
    auto prom = std::make_shared<std::promise<Json>>();
    std::future<Json> fut = prom->get_future();
    actor.post_async([prom = std::move(prom), fn = std::move(fn)](engine::EngineContext& ctx, engine::OrderGateway& gw) {
        try {
            prom->set_value(fn(ctx, gw));
        } catch (...) {
            prom->set_exception(std::current_exception());
        }
    });
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) == std::future_status::ready) {
        try {
            return fut.get();
        } catch (const std::future_error& e) {
            rethrow_broken(e, account);
        }
    }
    throw HttpError(503, "帳號 " + std::string(core::to_string(account)) + " 讀取逾時（" + seconds_text(timeout_ms) +
                             "s，不影響下單與其他帳號），請稍後重新整理");
}

// --------------------------------------------------------------------------------------------- replay cache
std::string request_fingerprint(const HttpRequest& req) {
    const std::string material = req.method + "\n" + req.path + "\n" + req.query + "\n" + req.body;
    const auto d = core::crypto::sha256(core::crypto::bytes_of(material));
    return core::crypto::hex_encode(core::crypto::ByteView(d.data(), d.size()));
}

bool WriteGuard::replay_seen(storage::LedgerDb& ledger, const std::string& key, const HttpRequest& req) {
    const auto stored = storage::get_idempotency_result(ledger, replay_kv_key(key));
    if (!stored || !stored->is_object()) return false;
    const std::string fp = stored->value("request_sha256", std::string());
    if (fp != request_fingerprint(req)) {
        throw HttpError(409, "此 X-Idempotency-Key 已用於內容不同的請求，請勿重複使用識別碼（請重新整理頁面後再送出）");
    }
    return true;
}

void WriteGuard::replay_store(storage::LedgerDb& ledger, const std::string& key, const HttpRequest& req,
                              const HttpResponse& resp, const std::string& now_iso) {
    if (resp.status < 200 || resp.status >= 300) return;
    Json payload = Json::object();
    payload["method"] = req.method;
    payload["path"] = req.path;
    payload["request_sha256"] = request_fingerprint(req);
    payload["status"] = resp.status;
    try {
        payload["response"] = codec::parse_json(resp.body);
    } catch (const codec::CodecError&) {
        return;  // only JSON bodies are replayable
    }
    storage::save_idempotency_result(ledger, replay_kv_key(key), payload, now_iso);
}

}  // namespace gt::api
