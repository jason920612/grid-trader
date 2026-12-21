// GridTrader route C - ShioajiTWBroker daily contract refresh, structured lookup, freshness, and reference/limit queries.
#include "broker/shioaji_tw.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"

#include <algorithm>

namespace gt::broker {
namespace {

std::string norm_date(const std::string& raw) {
    std::string s(core::text::py_strip(raw));
    std::replace(s.begin(), s.end(), '/', '-');
    return s.substr(0, 10);
}

std::optional<core::Px> positive(std::optional<core::Px> p) {
    return (p && p->is_positive()) ? p : std::nullopt;
}

std::optional<bool> wire_bool(const FeedJson& v) {
    if (v.is_boolean()) return v.get<bool>();
    return std::nullopt;
}

bool is_definite_contract_not_found(const RpcError& e) {
    return e.code == -32020 && !e.outcome_unknown() && e.exc_type() != "ContractMismatchError";
}

}  // namespace

bool ShioajiTWBroker::contract_fresh(const TwContract& c) const {
    const std::string today = today_tw();
    if (c.update_date.size() == 10 && c.update_date[4] == '-' && c.update_date[7] == '-') return c.update_date == today;
    const auto d = core::parse_iso_date(today);
    if (d && !deps_.calendar.snapshot()->is_trading_day(*d)) return true;
    // P1-20: on native HTTP transport during a trading day, an undated contract is never assumed fresh!
    if (deps_.sidecar->kind() == ShioajiTransportKind::Http) return false;
    // D05-F1 (P1-1): protect refetch_post08_day_ against concurrent refetch_thread_ / reconnect_thread_ writes.
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return refetch_post08_day_ == today;
}

void ShioajiTWBroker::maybe_refresh_daily_contracts(bool allow_post08_retry) {
    const std::string today = today_tw();
    FeedJson p;
    std::int64_t g0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (contracts_day_ != today) {
            contracts_.clear();
            stock_info_cache_.clear();  // V-11: invalidate stale prior-day disposition cache on day rollover
            contracts_day_ = today;
            refetch_attempts_ = 0;
            refetch_attempt_day_.clear();
        }
        if (refetch_done_day_ == today || !connected_ || refetch_inflight_) return;
        const auto local = core::to_taipei(deps_.clock.now_utc_ms()).local;
        const auto d = core::parse_iso_date(today);
        if (d && !deps_.calendar.snapshot()->is_trading_day(*d)) {
            refetch_done_day_ = today;
            return;
        }
        const int hm = local.time.minute_of_day();
        if (local.time.hour < 8) return;
        if (hm > 13 * 60 + 30) {
            refetch_done_day_ = today;
            return;
        }
        const std::int64_t now = deps_.clock.now_mono_ms();
        // D05-P1-4: throttle BOTH successful refreshes (3m/15m) AND failed attempts (30s/60s backoff).
        if (refetch_post08_day_ == today) {
            if (!allow_post08_retry) return;
            const std::int64_t interval = hm <= 9 * 60 + 15 ? 180'000 : 900'000;
            if (now - refetch_last_mono_ < interval) return;
        } else if (refetch_attempt_day_ == today) {
            const std::int64_t fail_backoff = refetch_attempts_ >= 3 ? 60'000 : 30'000;
            if (now - refetch_last_mono_ < fail_backoff) return;
        }
        refetch_inflight_ = true;
        refetch_inflight_gen_ = gen_.load();
        refetch_attempt_day_ = today;
        refetch_last_mono_ = now;
        ++refetch_attempts_;
        p = session_params();
        g0 = refetch_inflight_gen_;
    }
    // Run blocking 60s contract.fetch off-strand on a single-flight worker joined in ~ShioajiTWBroker().
    std::thread prev;
    bool launched = false;
    try {
        const std::lock_guard<std::mutex> rlock(refetch_mu_);
        if (!refetch_stopped_) {
            prev = std::move(refetch_thread_);
            refetch_thread_ = std::thread([this, today, p = std::move(p), g0]() mutable {
                RpcResult r = tl::unexpected(RpcError{-32000, "contract.fetch aborted", FeedJson(), true, false, "contract.fetch"});
                try { r = rpc("contract.fetch", std::move(p), 60'000); } catch (...) {}
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                refetch_inflight_ = false;
                refetch_inflight_gen_ = 0;
                if (gen_.load() == g0 && today_tw() == today) {
                    refetch_last_mono_ = deps_.clock.now_mono_ms();
                    if (r) {
                        // D12-F1 (P1-3): selective eviction — preserve already-verified today-dated entries.
                        std::erase_if(contracts_, [&](const auto& kv) { return kv.second.update_date != today; });
                        std::erase_if(stock_info_cache_, [&](const auto& kv) {
                            if (std::get<0>(kv.second) != today) return true;
                            const auto& cached = std::get<1>(kv.second);
                            if (!cached) return true;
                            return norm_date(wire_str(field(*cached, "update_date"))) != today;
                        });
                        refetch_post08_day_ = today;
                    }
                }
            });
            launched = true;
        }
    } catch (...) {
        launched = false;
    }
    if (prev.joinable()) prev.join();
    if (!launched) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        refetch_inflight_ = false;
        refetch_inflight_gen_ = 0;
    }
}

void ShioajiTWBroker::stop_async_contract_refresh() {
    std::thread w;
    {
        const std::lock_guard<std::mutex> lock(refetch_mu_);
        refetch_stopped_ = true;
        w = std::move(refetch_thread_);
    }
    if (!w.joinable()) return;
    if (w.get_id() == std::this_thread::get_id()) w.detach();
    else w.join();
}

ShioajiTWBroker::ContractLookup ShioajiTWBroker::lookup_contract(const std::string& code) {
    maybe_refresh_daily_contracts(false);
    FeedJson p;
    std::int64_t g0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto it = contracts_.find(code); it != contracts_.end()) {
            if (contract_fresh(it->second)) return {ContractLookup::Status::Found, it->second, std::nullopt};
            contracts_.erase(it);
        }
        if (contract_refresh_inflight_locked()) return {ContractLookup::Status::RefreshInflight, std::nullopt, std::nullopt};
        if (!connected_ || session_id_.empty()) return {ContractLookup::Status::TransientError, std::nullopt, std::nullopt};
        p = session_params();
        g0 = gen_.load();
    }
    p["code"] = code;
    auto r = rpc("contract.get", p);
    if (!r) {
        // D05-F2 (P1-2) & D12-F1 (P1-3): distinguish definite -32020 NotFound from transient timeout/5xx/disconnect,
        // and NEVER let a single invalid symbol (-32020) trigger a global 60s contract.fetch blackout.
        const bool def_not_found = is_definite_contract_not_found(r.error());
        if (!def_not_found) maybe_refresh_daily_contracts(true);
        return {def_not_found ? ContractLookup::Status::NotFound : ContractLookup::Status::TransientError,
                std::nullopt, r.error()};
    }
    FeedJson c = field(*r, "contract");
    if (!c.is_null() && !c.is_object()) return {ContractLookup::Status::TransientError, std::nullopt, std::nullopt};
    if (field(c, "limit_up").is_null()) {  // a v2 base contract without daily limits -> StockInfo
        auto info = rpc("contract.info", p);
        if (!info) {
            // D05-F3 (P2-1): only fall back to base contract on SDK_UNAVAILABLE (-32004) or definite NotFound (-32020);
            // transient timeout/5xx must fail transiently without caching a limit-less contract for the day!
            const bool fallback_ok = info.error().code == -32004 || is_definite_contract_not_found(info.error());
            if (!fallback_ok) return {ContractLookup::Status::TransientError, std::nullopt, info.error()};
        } else {
            const FeedJson& si = field(*info, "stock_info");
            if (!si.is_null() && !si.is_object()) return {ContractLookup::Status::TransientError, std::nullopt, std::nullopt};
            if (si.is_object()) {
                const std::string si_code = normalize_code(wire_str(field(si, "code")));
                if (!si_code.empty() && si_code != code) return {ContractLookup::Status::TransientError, std::nullopt, std::nullopt};
                if (!c.is_object()) c = FeedJson::object();
                // D12-F1 (P1-3): field-level merge so optional/omitted StockInfo update_date never wipes base contract metadata!
                for (auto it = si.begin(); it != si.end(); ++it) {
                    const auto& v = it.value();
                    if (v.is_null()) continue;
                    if (v.is_string() && core::text::py_strip(v.get_ref<const std::string&>()).empty()) continue;
                    c[it.key()] = v;
                }
            }
        }
    }
    const std::string ret_code = normalize_code(wire_str(field(c, "code")));
    if (!ret_code.empty() && ret_code != code) return {ContractLookup::Status::TransientError, std::nullopt, std::nullopt};
    TwContract out;
    out.code = code;
    out.exchange = wire_str(field(c, "exchange"));
    out.reference = positive(wire_px(field(c, "reference")));
    out.limit_up = positive(wire_px(field(c, "limit_up")));
    out.limit_down = positive(wire_px(field(c, "limit_down")));
    out.update_date = norm_date(wire_str(field(c, "update_date")));
    out.trading_suspended = wire_bool(field(c, "trading_suspended")).value_or(false);
    bool needs_post08_retry = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == g0) {
            const std::string today = today_tw();
            const bool fresh = contract_fresh(out);
            if (out.update_date == today) {
                contract_update_seen_day_ = out.update_date;
                refetch_done_day_ = today;  // V-11: lock daily refetch once a real today update_date is observed
            } else if ((!out.update_date.empty() && out.update_date != today) || !fresh) {
                // D12-F1 (P1-3): only retry on explicit stale update_date or non-fresh contract (never loop on valid undated Python contracts!)
                needs_post08_retry = true;
            }
            if (fresh) contracts_[code] = out;
        }
    }
    if (needs_post08_retry) maybe_refresh_daily_contracts(true);
    return {ContractLookup::Status::Found, std::move(out), std::nullopt};
}

std::optional<TwContract> ShioajiTWBroker::contract(const std::string& code) {
    return lookup_contract(code).contract;
}

std::optional<core::Px> ShioajiTWBroker::get_reference_price(const std::string& symbol) {
    const auto c = contract(normalize_code(symbol));
    if (!c || !contract_fresh(*c)) return std::nullopt;
    return c->reference;
}

std::pair<std::optional<core::Px>, std::optional<core::Px>> ShioajiTWBroker::get_price_limits(const std::string& symbol) {
    const auto c = contract(normalize_code(symbol));
    // V-P1-05: distinguish unavailable/stale contract (throw -> gateway Fail-Closed) from genuine exchange no-limit.
    if (!c || !contract_fresh(*c)) {
        throw std::runtime_error("台股標的 " + symbol + " 今日合約漲跌停資料尚未就緒或查詢失敗");
    }
    return {c->limit_down, c->limit_up};
}

}  // namespace gt::broker
