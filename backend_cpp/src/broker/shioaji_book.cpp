// GridTrader route C - focused single-symbol order book subscriptions (TW L2 5-level & US L1 BBO) and snapshot L1 hints.
#include "broker/quote_safety.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/session_us.hpp"

#include <algorithm>
#include <cstdint>

namespace gt::broker {
namespace {

std::optional<core::Px> pos_px(const FeedJson& v) {
    const auto p = wire_px(v);
    return (p && p->is_positive()) ? p : std::nullopt;
}

std::string normalize_us_session(const FeedJson& obj) {
    const FeedJson& raw = field(obj, "session");
    if (raw.is_null()) return {};
    const std::string s = core::text::ascii_lower(core::text::py_strip(wire_str(raw.is_object() ? field(raw, "value") : raw)));
    if (s.empty()) return {};
    if (s.find("pre") != std::string::npos) return "pre";
    if (s.find("after") != std::string::npos || s.find("post") != std::string::npos) return "after";
    if (s.find("overnight") != std::string::npos) return "overnight";
    if (s.find("regular") != std::string::npos) return "regular";
    return "unknown";  // H10: preserve unrecognized/unknown US session so trading BBO/RTH never accepts it!
}

struct UsSession {
    std::string name;
    bool extended;
    bool regular() const { return !extended && name == "regular"; }
};

// Infer an absent session only from the source instant, including New York's DST offset.
UsSession us_session_at(const FeedJson& obj, std::int64_t ts) {
    auto name = normalize_us_session(obj);
    bool extended = us_session_is_extended(obj);
    if (name.empty()) {
        if (ts <= 0) return {{}, true};
        const int minute = core::to_new_york(ts).local.time.minute_of_day();
        name = minute < 9 * 60 + 30 ? "pre" : (minute < 16 * 60 ? "regular" : "after");
        extended = extended || name != "regular";
    }
    return {std::move(name), extended};
}

bool non_realtime_feed(const FeedJson& obj) {
    if (field(obj, "stale").is_boolean() && field(obj, "stale").get<bool>()) return true;
    const auto& fr = field(obj, "freshness");
    if (!fr.is_object()) return false;
    const auto delayed = [](const FeedJson& v) {
        const auto s = core::text::ascii_lower(wire_str(v.is_object() ? field(v, "value") : v));
        return !s.empty() && s != "realtime";
    };
    return (field(fr, "stale").is_boolean() && field(fr, "stale").get<bool>()) ||
           (field(fr, "is_realtime").is_boolean() && !field(fr, "is_realtime").get<bool>()) ||
           delayed(field(fr, "status")) || delayed(field(fr, "feed"));
}

core::Px us_quote_px(core::Px p) noexcept {
    // P1-19: preserve 4 dp below $1.00 (core::Px is 1e-4 scaled); round >= $1.00 to 2 dp.
    return p < core::Px::from_units(1) ? p : feeds::r2(p);
}

struct UsEventTs {
    std::optional<std::int64_t> primary_ms;
    bool future_reject{false};
    bool stale{true};
};

// P0-11: prefer authoritative exchange_datetime over vendor datetime; NEVER fall back if exchange_datetime is malformed!
UsEventTs parse_us_event_ts(const FeedJson& obj, std::int64_t now_utc) {
    UsEventTs r;
    const std::string ex_raw = std::string(core::text::py_strip(wire_str(field(obj, "exchange_datetime"))));
    const auto ex_ts = ex_raw.empty() ? std::nullopt : core::parse_iso8601_utc_ms(ex_raw, core::NaiveTz::RejectNaive);
    if (!ex_raw.empty() && !ex_ts) {
        r.stale = true;
        return r;  // malformed exchange_datetime fails closed instead of falling back to vendor datetime!
    }
    const auto vd_ts = core::parse_iso8601_utc_ms(wire_str(field(obj, "datetime")), core::NaiveTz::RejectNaive);
    if ((ex_ts && (*ex_ts - now_utc > kUsSnapshotFreshMs)) || (vd_ts && (*vd_ts - now_utc > kUsSnapshotFreshMs))) {
        r.future_reject = true;
        return r;
    }
    r.primary_ms = ex_ts ? ex_ts : vd_ts;
    if (!r.primary_ms) {
        r.stale = true;
        return r;
    }
    const bool ex_stale = ex_ts && (now_utc - *ex_ts > kUsSnapshotFreshMs);
    const bool vd_stale = vd_ts && (now_utc - *vd_ts > kUsSnapshotFreshMs);
    r.stale = ex_stale || vd_stale;
    return r;
}

}  // namespace

bool us_session_is_extended(const FeedJson& obj) {
    const FeedJson& raw = field(obj, "session");
    const std::string session = core::text::ascii_lower(wire_str(raw.is_object() ? field(raw, "value") : raw));
    const auto flag = [](const FeedJson& o) { return field(o, "is_extended_hours").is_boolean() && field(o, "is_extended_hours").get<bool>(); };
    return session.find("pre") != std::string::npos || session.find("after") != std::string::npos ||
           session.find("post") != std::string::npos || session.find("overnight") != std::string::npos || flag(obj) ||
           (raw.is_object() && flag(raw));
}

UsSnapshotFlags us_snapshot_flags(const FeedJson& snap, std::int64_t now_utc_ms) {
    UsSnapshotFlags f;
    // P0-11: NEVER fabricate wall-clock now_utc_ms when ts is missing/unparseable!
    f.ts_utc_ms = 0;
    const FeedJson& ts = field(snap, "ts");
    if (const auto raw = wire_int(ts); raw && *raw > 0) {
        // P1-17: checked range conversion (ns >= 1e17, us >= 1e14, ms >= 1e11, s in [1e9, 4.1e9]).
        if (*raw >= 100'000'000'000'000'000LL) {
            f.ts_utc_ms = *raw / 1'000'000LL;
            f.ts_valid = true;
        } else if (*raw >= 100'000'000'000'000LL) {
            f.ts_utc_ms = *raw / 1'000LL;
            f.ts_valid = true;
        } else if (*raw >= 100'000'000'000LL) {
            f.ts_utc_ms = *raw;
            f.ts_valid = true;
        } else if (*raw >= 1'000'000'000LL && *raw <= 4'102'444'800LL) {
            f.ts_utc_ms = *raw * 1'000LL;
            f.ts_valid = true;
        }
    } else if (ts.is_string()) {
        if (const auto ms = core::parse_iso8601_utc_ms(ts.get<std::string>(), core::NaiveTz::RejectNaive)) {
            f.ts_utc_ms = *ms;
            f.ts_valid = true;
        }
    }
    f.non_realtime = non_realtime_feed(snap) || field(snap, "simtrade") == true;
    f.is_stale = f.non_realtime || !f.ts_valid || now_utc_ms - f.ts_utc_ms > kUsSnapshotFreshMs ||
                 f.ts_utc_ms - now_utc_ms > kUsSnapshotFreshMs;
    const auto session = us_session_at(snap, f.ts_utc_ms);
    f.premarket = session.name == "pre";
    f.extended = session.extended;
    const auto open = wire_px(field(snap, "open"));
    // P0-11 + P2-08: untimed, future, prior-day, or explicit unknown-session snapshots are NEVER rth_session_ready.
    const bool same_ny_day = f.ts_valid && quote_source_time_valid(f.ts_utc_ms, now_utc_ms) &&
                             core::to_new_york(f.ts_utc_ms).local.date == core::to_new_york(now_utc_ms).local.date;
    f.rth_session_ready = same_ny_day && open && open->is_positive() && session.regular() && !f.non_realtime;
    const auto tstat = wire_int(field(snap, "tradable_status"));
    f.has_tradable_status = tstat.has_value();
    f.is_halted = tstat && (*tstat == 2 || *tstat == 3);
    f.explicitly_tradable = tstat && (*tstat == 1);
    return f;
}

std::optional<LiveBookEvent> parse_snapshot_book_hint(const std::string& sym, const FeedJson& snap,
                                                      std::int64_t ts_utc_ms, bool is_us, bool stale) {
    if (sym.empty() || !snap.is_object()) return std::nullopt;
    const auto bp = pos_px(field(snap, "buy_price"));
    const auto ap = pos_px(field(snap, "sell_price"));
    if (!bp && !ap) return std::nullopt;
    LiveBookEvent ev;
    ev.symbol = sym;
    ev.intraday_odd = false;
    ev.depth_levels = 1;
    ev.ts_utc_ms = ts_utc_ms;
    ev.stale = stale;
    ev.source = "snapshot";
    if (is_us) {
        const std::string ns = normalize_us_session(snap);
        ev.session = (ns == "unknown") ? std::string() : ns;
    }
    if (bp) ev.bids.push_back(LiveBookLevel{*bp, std::max<std::int64_t>(wire_int(field(snap, "buy_volume")).value_or(0), 0), 0});
    if (ap) ev.asks.push_back(LiveBookLevel{*ap, std::max<std::int64_t>(wire_int(field(snap, "sell_volume")).value_or(0), 0), 0});
    return ev;
}

std::optional<LiveTradeEvent> parse_live_trade_from_tick(const std::string& sym, bool intraday_odd, core::Px price,
                                                         const FeedJson& tick, std::int64_t ts_utc_ms, bool is_us) {
    if (sym.empty() || !price.is_positive()) return std::nullopt;
    const std::int64_t vol = std::max<std::int64_t>(wire_int(field(tick, "volume")).value_or(0), 0);
    if (vol <= 0) return std::nullopt;
    LiveTradeEvent tr;
    tr.symbol = sym;
    tr.intraday_odd = intraday_odd;
    // P3-01: preserve 4 dp for US sub-$1 prints (core::Px is 1e-4 scaled); round >= $1 and TW to 2 dp.
    tr.price = (is_us && price < core::Px::from_units(1)) ? price : feeds::r2(price);
    tr.volume = vol;
    tr.ts_utc_ms = ts_utc_ms;
    const auto tt = wire_int(field(tick, "tick_type"));
    if (tt && (*tt == 1 || *tt == 2)) tr.tick_type = static_cast<std::int8_t>(*tt);
    if (const auto bv = wire_int(field(tick, "bid_side_total_vol")); bv && *bv >= 0) tr.bid_side_total_vol = *bv;
    if (const auto av = wire_int(field(tick, "ask_side_total_vol")); av && *av >= 0) tr.ask_side_total_vol = *av;
    if (is_us) {
        const std::string ns = normalize_us_session(tick);
        tr.session = (ns == "unknown") ? std::string() : ns;
    }
    return tr;
}

std::int64_t ShioajiTWBroker::tw_focus_extra_count_locked() const noexcept {
    std::int64_t n = 0;
    if (!focus_active_sym_.empty()) {
        if (!focus_active_odd_) n += 1;
        if (focus_tick_extra_) n += 1;
        if (focus_odd_extra_) n += 2;
    }
    return n;
}

std::int64_t ShioajiTWBroker::tw_stream_count_locked() const noexcept {
    return static_cast<std::int64_t>(subscribed_.size() + 2 * odd_subscribed_.size()) + tw_focus_extra_count_locked();
}

std::int64_t ShioajiUSBroker::us_focus_extra_count_locked() const noexcept {
    std::int64_t n = 0;
    if (!focus_active_sym_.empty()) {
        n += 1;
        if (focus_tick_extra_) n += 1;
    }
    return n;
}

std::int64_t ShioajiUSBroker::us_stream_count_locked() const noexcept {
    return static_cast<std::int64_t>(subscribed_.size()) + us_focus_extra_count_locked();
}

std::optional<feeds::Quote> ShioajiUSBroker::parse_snapshot(const std::string& sym, const FeedJson& snap,
                                                            std::optional<LiveBookEvent>* out_book) {
    auto close = wire_px(field(snap, "close"));
    if (!close || !close->is_positive()) close = wire_px(field(snap, "last_price"));
    if (!close || !close->is_positive()) return std::nullopt;
    // M4-Fix-2 P1-14: a polled snapshot is trigger-grade ONLY when it is a verified, fresh (<= 60 s) regular-session print
    const UsSnapshotFlags flags = us_snapshot_flags(snap, deps_.clock.now_utc_ms());
    feeds::Quote q;
    q.origin = feeds::QuoteOrigin::Snapshot;
    q.ts_utc_ms = flags.ts_utc_ms;
    q.is_stale = flags.is_stale;
    const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(sym);
    const bool live = base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot;
    const core::Px hi = live ? core::max_of(base.high_52w, *close) : *close;
    const core::Px lo = live && base.low_52w.is_positive() ? core::min_of(base.low_52w, *close) : *close;
    const auto ref = wire_px(field(snap, "reference"));
    if (ref && ref->is_positive()) q.prev_close = us_quote_px(*ref);
    q.symbol = sym;
    q.price = us_quote_px(*close);
    q.change_pct = core::round_to(feeds::exact_ratio(feeds::number_text(field(snap, "change_rate")).value_or("0"))
                                      .value_or(core::Ratio{}), 2, core::Round::HalfEven);
    q.high_52w = us_quote_px(hi);
    q.low_52w = us_quote_px(lo);
    q.drawdown_pct = feeds::pct_change(*close, hi);
    q.source = feeds::QuoteSource::ShioajiUs;
    q.high_52w_is_live = live;
    q.rth_session_ready = flags.rth_session_ready && !flags.is_halted;
    if (flags.extended) q.extended_session = flags.premarket ? feeds::ExtendedSession::Pre : feeds::ExtendedSession::Post;
    q.is_halted = flags.is_halted;
    q.halt_status_verified = flags.explicitly_tradable && !flags.is_stale && !flags.non_realtime && !flags.is_halted;
    q.display_only = flags.non_realtime;
    // P1-01: pure parsing only — caller writes snap_book_ inside store_snapshot() under mutex_.
    if (out_book != nullptr) *out_book = parse_snapshot_book_hint(sym, snap, q.ts_utc_ms, true, q.is_stale);
    return q;
}

std::optional<LiveBookEvent> ShioajiTWBroker::snapshot_book_hint(const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = snap_book_.find(code);
    return it == snap_book_.end() ? std::nullopt : std::optional<LiveBookEvent>(it->second);
}

std::optional<LiveBookEvent> ShioajiUSBroker::snapshot_book_hint(const std::string& symbol) {
    const std::string sym = norm(symbol);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = snap_book_.find(sym);
    return it == snap_book_.end() ? std::nullopt : std::optional<LiveBookEvent>(it->second);
}

bool ShioajiTWBroker::set_book_focus(const std::string& symbol, bool intraday_odd) {
    const std::string code = normalize_code(symbol);
    if (code.empty()) return false;
    const std::lock_guard<std::mutex> rpc_lock(sub_rpc_mu_);
    std::string sid, prev_sym;
    std::int64_t g0 = 0, lid0 = 0;
    bool prev_odd = false, prev_tick_extra = false, prev_odd_extra = false;
    bool has_com = false, has_odd = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        focus_sym_ = code;
        focus_odd_ = intraday_odd;
        if (!is_healthy() || session_id_.empty()) return false;
        if (focus_active_sym_ == code && focus_active_odd_ == intraday_odd) return true;
        sid = session_id_;
        lid0 = login_id_;
        g0 = gen_.load();
        prev_sym = focus_active_sym_;
        prev_odd = focus_active_odd_;
        prev_tick_extra = focus_tick_extra_;
        prev_odd_extra = focus_odd_extra_;
        has_com = subscribed_.count(code) != 0;
        has_odd = odd_subscribed_.count(code) != 0;
    }
    const auto sub = [&](const std::string& c, const char* qt, bool odd, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
        if (lid0 > 0) p["login_id"] = lid0;  // R7-21: login-generation isolation on quote focus RPCs
        p["code"] = c;
        p["quote_type"] = qt;
        p["intraday_odd"] = odd;
        return rpc(on ? "quote.subscribe" : "quote.unsubscribe", std::move(p)).has_value();
    };
    // Unsubscribe prior focused streams strictly outside mutex_ (D05-P1-3), never touching subscribed_/odd_subscribed_.
    if (!prev_sym.empty()) {
        if (!prev_odd && (prev_sym != code || intraday_odd)) (void)sub(prev_sym, "bidask", false, false);
        if (prev_tick_extra && prev_sym != code) {
            bool owned_by_plan = false;
            {
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                owned_by_plan = subscribed_.count(prev_sym) != 0;
            }
            if (!owned_by_plan) (void)sub(prev_sym, "tick", false, false);
        }
        if (prev_odd_extra && (prev_sym != code || !intraday_odd)) {
            bool owned_by_plan = false;
            {
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                owned_by_plan = odd_subscribed_.count(prev_sym) != 0;
            }
            if (!owned_by_plan) {
                (void)sub(prev_sym, "tick", true, false);
                (void)sub(prev_sym, "bidask", true, false);
            }
        }
    }
    // P2-01: compute REAL remaining headroom against 150-stream cap (subtracting plan + kept focus streams).
    std::int64_t headroom = 0;
    bool kept_com_book = false, kept_tick_extra = false, kept_odd_extra = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() != g0 || session_id_ != sid) return false;
        has_com = subscribed_.count(code) != 0;
        has_odd = odd_subscribed_.count(code) != 0;
        kept_com_book = (prev_sym == code && !prev_odd && !intraday_odd);
        kept_tick_extra = (prev_sym == code && prev_tick_extra && !has_com);
        kept_odd_extra = (prev_sym == code && prev_odd && prev_odd_extra && intraday_odd && !has_odd);
        const std::int64_t plan_used = static_cast<std::int64_t>(subscribed_.size() + 2 * odd_subscribed_.size());
        const std::int64_t kept_used = (kept_com_book ? 1 : 0) + (kept_tick_extra ? 1 : 0) + (kept_odd_extra ? 2 : 0);
        headroom = std::max<std::int64_t>(0, stream_budget("tw") - plan_used - kept_used);
    }
    const std::int64_t need_book = !intraday_odd ? (kept_com_book ? 0 : 1) : ((has_odd || kept_odd_extra) ? 0 : 2);
    const std::int64_t need_tick = (!has_com && !kept_tick_extra) ? 1 : 0;
    bool new_odd_extra = kept_odd_extra;
    bool book_ok = false;
    if (headroom >= need_book) {
        if (!intraday_odd) {
            book_ok = kept_com_book || sub(code, "bidask", false, true);
        } else if (has_odd || kept_odd_extra) {
            book_ok = true;
        } else if (sub(code, "tick", true, true)) {
            if (sub(code, "bidask", true, true)) {
                new_odd_extra = true;
                book_ok = true;
            } else {
                (void)sub(code, "tick", true, false);
            }
        }
    }
    bool new_tick_extra = kept_tick_extra;
    if (book_ok) {
        if (need_tick > 0 && headroom >= need_book + need_tick) {
            if (sub(code, "tick", false, true)) new_tick_extra = true;
        }
    } else if (kept_tick_extra && !has_com) {
        // P2-01: roll back kept extra tick so failed focus switch never leaks an orphan stream.
        (void)sub(code, "tick", false, false);
        new_tick_extra = false;
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != g0 || session_id_ != sid) return false;
    if (book_ok) {
        focus_active_sym_ = code;
        focus_active_odd_ = intraday_odd;
        focus_tick_extra_ = new_tick_extra && subscribed_.count(code) == 0;
        focus_odd_extra_ = new_odd_extra && odd_subscribed_.count(code) == 0;
    } else {
        focus_active_sym_.clear();
        focus_active_odd_ = false;
        focus_tick_extra_ = false;
        focus_odd_extra_ = false;
    }
    (void)deps_.pool.grant_streams(session_id_, "tw", tw_stream_count_locked());
    return book_ok;
}

bool ShioajiUSBroker::set_book_focus(const std::string& symbol, bool /*intraday_odd*/) {
    const std::string sym = norm(symbol);
    if (sym.empty()) return false;
    const std::lock_guard<std::mutex> rpc_lock(sub_rpc_mu_);
    std::string sid, prev_sym;
    std::int64_t g0 = 0, lid0 = 0;
    bool prev_tick_extra = false, has_tick = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        focus_sym_ = sym;
        if (!is_healthy() || session_id_.empty()) return false;
        if (focus_active_sym_ == sym) return true;
        sid = session_id_;
        lid0 = login_id_;
        g0 = gen_.load();
        prev_sym = focus_active_sym_;
        prev_tick_extra = focus_tick_extra_;
        has_tick = subscribed_.count(sym) != 0;
    }
    const auto sub = [&](const std::string& c, const char* qt, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
        if (lid0 > 0) p["login_id"] = lid0;  // R7-21: login-generation isolation on US quote focus RPCs
        p["code"] = c;
        p["quote_type"] = qt;
        p["region"] = "US";
        return rpc(on ? "quote.subscribe" : "quote.unsubscribe", std::move(p)).has_value();
    };
    if (!prev_sym.empty() && prev_sym != sym) {
        (void)sub(prev_sym, "bidask", false);
        if (prev_tick_extra) {
            bool owned_by_plan = false;
            {
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                owned_by_plan = subscribed_.count(prev_sym) != 0;
            }
            if (!owned_by_plan) (void)sub(prev_sym, "tick", false);
        }
    }
    // P2-01: enforce REAL 150-stream headroom for US focus, and subscribe bidask BEFORE optional extra tick (zero leak!).
    std::int64_t headroom = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() != g0 || session_id_ != sid) return false;
        has_tick = subscribed_.count(sym) != 0;
        headroom = std::max<std::int64_t>(0, stream_budget("us") - static_cast<std::int64_t>(subscribed_.size()));
    }
    const bool book_ok = (headroom >= 1) && sub(sym, "bidask", true);
    bool new_tick_extra = false;
    if (book_ok && !has_tick && headroom >= 2) {
        if (sub(sym, "tick", true)) new_tick_extra = true;
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != g0 || session_id_ != sid) return false;
    if (book_ok) {
        focus_active_sym_ = sym;
        focus_tick_extra_ = new_tick_extra && subscribed_.count(sym) == 0;
    } else {
        focus_active_sym_.clear();
        focus_tick_extra_ = false;
    }
    (void)deps_.pool.grant_streams(session_id_, "us", us_stream_count_locked());
    return book_ok;
}

std::optional<feeds::Quote> ShioajiTWBroker::verify_live_snapshot_quote(const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    if (code.empty()) return std::nullopt;
    const std::lock_guard<std::mutex> flight(quota_.single_flight(code));
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        p = session_params();
    }
    if (!contract(code)) return std::nullopt;
    quota_.record_snapshot_call(1);
    p["codes"] = FeedJson::array({code});
    auto r = rpc("quote.snapshots", std::move(p));
    if (!r || !field(*r, "snapshots").is_array() || field(*r, "snapshots").size() != 1) return std::nullopt;
    const FeedJson& row = field(*r, "snapshots")[0];
    const std::string rcode = normalize_code(wire_str(field(row, "code")));
    if (!field(row, "code").is_string() || rcode != code) return std::nullopt;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::optional<LiveBookEvent> book_hint;
    auto q = parse_snapshot(code, row, &book_hint);
    if (!q || !q->price.is_positive()) return std::nullopt;
    const auto prior = snap_cache_.find(code);
    if (newer_same_day_quote(prior == snap_cache_.end() ? nullptr : &prior->second.second,
                             tick_halt_, code, q->ts_utc_ms, deps_.clock.now_utc_ms(), true)) return std::nullopt;
    if (book_hint) snap_book_[code] = *book_hint;
    // P2-09: preserve source timestamp age on TW snapshot BBO so a 120s-old snapshot never masquerades as 0ms-old!
    if (!q->is_stale && !q->is_halted && q->ts_utc_ms > 0 && book_hint && !book_hint->bids.empty() && !book_hint->asks.empty() &&
        trading_mid(book_hint->bids.front().price, book_hint->asks.front().price).is_positive()) {
        const std::int64_t src_age_ms = std::max<std::int64_t>(0, deps_.clock.now_utc_ms() - q->ts_utc_ms);
        BestBidAsk& cb = common_book_[code];
        cb.bid1 = book_hint->bids.front().price;
        cb.ask1 = book_hint->asks.front().price;
        cb.book_age_ms = deps_.clock.now_mono_ms() - src_age_ms;
        common_book_day_[code] = today_tw();
    }
    return q;
}

std::optional<feeds::Quote> ShioajiUSBroker::verify_live_snapshot_quote(const std::string& symbol) {
    const std::string sym = norm(symbol);
    if (sym.empty()) return std::nullopt;
    const std::lock_guard<std::mutex> flight(quota_.single_flight(sym));
    FeedJson p;
    std::string sid0;
    std::int64_t lid0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        sid0 = session_id_;
        lid0 = login_id_;
        p = session_params();
    }
    quota_.record_snapshot_call(1);
    p["codes"] = FeedJson::array({sym});
    p["region"] = "US";
    auto r = rpc("quote.snapshots", std::move(p));
    if (!r || !field(*r, "snapshots").is_array() || field(*r, "snapshots").size() != 1) return std::nullopt;
    const FeedJson& row = field(*r, "snapshots")[0];
    const std::string rcode = norm(wire_str(field(row, "code")));
    if (!field(row, "code").is_string() || rcode != sym) return std::nullopt;
    std::optional<LiveBookEvent> book_hint;
    auto q = parse_snapshot(sym, row, &book_hint);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_ != sid0 || login_id_ != lid0) return std::nullopt;  // M06: login-fenced snapshot
    if (!q || !q->price.is_positive()) {
        observe_snapshot_halt_locked(sym, row);
        return std::nullopt;
    }
    const auto prior = snap_cache_.find(sym);
    if (newer_same_day_quote(prior == snap_cache_.end() ? nullptr : &prior->second.second,
                             quote_halts_, sym, q->ts_utc_ms, deps_.clock.now_utc_ms(), false) ||
        !apply_snapshot_status_locked(sym, *q, row)) return std::nullopt;
    const auto mono = deps_.clock.now_mono_ms();
    const auto now_utc = deps_.clock.now_utc_ms();
    const auto price_trusted = verify_us_snapshot_price_locked(sym, *q, mono);
    if (!price_trusted) return std::nullopt;
    // A thin print needs BOTH a fresh, same-login streamed book for this symbol and an explicit live status.
    if (*price_trusted && q->is_stale && valid_rth_today(&*q, now_utc, false) &&
        wire_int(field(row, "tradable_status")) == 1 && market::us_market_session(now_utc).is_rth) {
        q->halt_status_verified = fresh_symbol_book_locked(sym, now_utc, mono);
    }
    if (*price_trusted && q->ts_utc_ms > 0 && !q->is_stale && !q->display_only && !q->is_halted) last_quote_rpc_mono_ = mono;
    if (*price_trusted && book_hint) snap_book_[sym] = *book_hint;
    // H10: ONLY regular-session, non-stale, non-halted snapshots with valid ts may update trading last_book_ (source-aged)!
    if (!q->is_stale && q->rth_session_ready && !q->is_halted && q->ts_utc_ms > 0 && book_hint &&
        !book_hint->bids.empty() && !book_hint->asks.empty() &&
        trading_mid(book_hint->bids.front().price, book_hint->asks.front().price).is_positive()) {
        const std::int64_t src_age_ms = std::max<std::int64_t>(0, now_utc - q->ts_utc_ms);
        last_book_[sym] = UsBook{{book_hint->bids.front().price, book_hint->asks.front().price, mono - src_age_ms}, 0, 0};
    }
    return q;
}

std::optional<BestBidAsk> ShioajiUSBroker::get_best_bid_ask(const std::string& symbol) {
    const std::string sym = norm(symbol);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = last_book_.find(sym);
    if (it == last_book_.end()) return std::nullopt;
    BestBidAsk out = it->second;
    const std::int64_t now = deps_.clock.now_mono_ms();
    out.book_age_ms = std::max<std::int64_t>(now - it->second.book_age_ms.value_or(now), 0);
    return out;
}

std::optional<feeds::Quote> ShioajiUSBroker::on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade) {
    const std::string sym = norm(wire_str(field(params, "code")));
    if (sym.empty()) return std::nullopt;
    const FeedJson& tick = field(params, "tick");
    const auto prev_it = snap_cache_.find(sym);
    const feeds::Quote* prev_q = prev_it == snap_cache_.end() ? nullptr : &prev_it->second.second;
    const std::int64_t now_utc = deps_.clock.now_utc_ms();
    const UsEventTs ets = parse_us_event_ts(tick, now_utc);
    market::TickUpdate t;
    t.ts_utc_ms = ets.primary_ms.value_or(0);  // P0-11: NEVER fabricate now_utc!
    if (ets.future_reject || newer_same_day_quote(prev_q, quote_halts_, sym, t.ts_utc_ms, now_utc, false)) return std::nullopt;
    t.simtrade = field(params, "simtrade").is_boolean() ? std::optional<bool>(field(params, "simtrade").get<bool>()) : std::nullopt;
    const bool non_realtime = non_realtime_feed(tick);
    core::Px resume_reference;
    if (t.simtrade && !*t.simtrade) {
        halt_book_.note_symbol_exchange(sym, wire_str(field(tick, "exchange")));
        if (predates_resume(sym, t.ts_utc_ms)) return std::nullopt;
        resume_reference = observe_us_status_locked(sym, tick, t.ts_utc_ms, non_realtime);
    }
    const auto close = wire_px(field(tick, "close"));
    const auto price = wire_px(field(tick, "price"));
    // P0-11 + H10: if updates_last is present, it MUST be boolean true; structured price-only ticks without close
    // MUST explicitly carry updates_last: true before being promoted as a trade!
    const FeedJson& ul = field(tick, "updates_last");
    if (!ul.is_null() && (!ul.is_boolean() || !ul.get<bool>())) return std::nullopt;
    const bool explicit_ul_true = ul.is_boolean() && ul.get<bool>();
    std::optional<core::Px> eff = (close && close->is_positive())
                                      ? close
                                      : ((explicit_ul_true && price && price->is_positive()) ? price : std::nullopt);
    if (!eff || !eff->is_positive()) return std::nullopt;

    t.close = *eff;
    t.volume = wire_int(field(tick, "volume")).value_or(0);
    t.open = wire_px(field(tick, "open")).value_or(core::Px{});
    t.high = wire_px(field(tick, "high")).value_or(*eff);
    t.low = wire_px(field(tick, "low")).value_or(*eff);
    const auto session = us_session_at(tick, t.ts_utc_ms);
    std::optional<feeds::ExtendedSession> ext_sess;
    if (session.name == "pre") ext_sess = feeds::ExtendedSession::Pre;
    else if (session.name == "after" || session.name == "overnight") ext_sess = feeds::ExtendedSession::Post;
    const bool stale = non_realtime || ets.stale;
    if (!t.simtrade.has_value() || *t.simtrade) {
        (void)deps_.board.apply_tick(core::Symbol(sym), core::OrderLot::Common, t);
        return std::nullopt;
    }
    if (halt_book_.is_halted(sym) || (!session.extended && !non_realtime && t.volume <= 0)) return std::nullopt;
    const bool halted = halted_locked(sym);
    const bool rth_ready = !halted && !stale && t.open.is_positive() && session.regular() && t.volume > 0;
    const auto obs_us = wire_int(field(tick, "exchange_datetime_us"))
        .value_or(wire_int(field(tick, "datetime_us")).value_or(t.ts_utc_ms * 1'000LL));
    if (rth_ready && obs_us < own_tick_ts_[sym]) return std::nullopt;
    const std::int64_t mono = deps_.clock.now_mono_ms();
    const auto wire_ref = pos_px(field(tick, "reference"));
    const auto snap_ref = pos_px(field(tick, "_snap_reference"));
    const auto spike_ref = snap_ref ? snap_ref : wire_ref;
    // Only the new print's own open can corroborate an independently fetched daily reference.
    const auto anchor = spike_ref.value_or(t.open == resume_reference ? t.open : core::Px{});
    const bool first = !healthy_rth_today(prev_q, now_utc, false) && !spike_ref && !spike_candidate_.contains(sym);
    if (rth_ready && !us_tick_spike_passes(sym, *eff, anchor, prev_q, mono, t.ts_utc_ms)) {
        if (first && t.ts_utc_ms > 0 && spike_candidate_.at(sym).side == 0)
            check_first_tick_reference(sym, params, spike_candidate_.at(sym));
        return std::nullopt;
    }
    if (rth_ready) {
        own_tick_ts_[sym] = obs_us;
        (void)deps_.board.apply_tick(core::Symbol(sym), core::OrderLot::Common, t, now_utc + kUsSnapshotFreshMs);
        last_stream_mono_ = mono - std::max<std::int64_t>(0, now_utc - t.ts_utc_ms);
    } else if (prev_q != nullptr && (t.ts_utc_ms <= 0 || t.ts_utc_ms < prev_q->ts_utc_ms)) {
        return std::nullopt;
    }
    last_ok_mono_ = mono;
    if (out_trade != nullptr && t.ts_utc_ms > 0) {
        // NEW-P2-01: preserve individual execution `price` over `close` for LiveTradeEvent!
        core::Px trade_px = (price && price->is_positive()) ? *price : *eff;
        if (session.extended && !(price && price->is_positive())) {
            if (const auto ec = wire_px(field(tick, "ext_close")); ec && ec->is_positive()) trade_px = *ec;
        }
        *out_trade = parse_live_trade_from_tick(sym, false, trade_px, tick, t.ts_utc_ms, true);
    }
    const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(sym);
    bool live = base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot;
    core::Px hi = *eff, lo = *eff;
    if (live) {
        hi = core::max_of(base.high_52w, *eff);
        lo = base.low_52w.is_positive() ? core::min_of(base.low_52w, *eff) : *eff;
    } else if (prev_q != nullptr && prev_q->high_52w_is_live) {
        hi = core::max_of(prev_q->high_52w, *eff);
        lo = prev_q->low_52w.is_positive() ? core::min_of(prev_q->low_52w, *eff) : *eff;
        live = true;
    }
    feeds::Quote q;
    q.symbol = sym;
    q.price = us_quote_px(*eff);
    q.high_52w = us_quote_px(hi);
    q.low_52w = us_quote_px(lo);
    const core::Px price_chg = wire_px(field(tick, "price_chg")).value_or(core::Px{});
    if (spike_ref) q.prev_close = us_quote_px(*spike_ref);
    else if (trusted_us_anchor_source(base) && !predates_resume(sym, base.ts_utc_ms) && base.prev_close.is_positive())
        q.prev_close = us_quote_px(base.prev_close);
    else if (prev_q && trusted_us_anchor_source(*prev_q) && !predates_resume(sym, prev_q->ts_utc_ms) && prev_q->prev_close.is_positive())
        q.prev_close = prev_q->prev_close;
    else if (!price_chg.is_zero() && (*eff - price_chg).is_positive()) q.prev_close = us_quote_px(*eff - price_chg);
    const auto pct_txt = feeds::number_text(field(tick, "pct_chg"));
    q.change_pct = pct_txt ? core::round_to(feeds::exact_ratio(*pct_txt).value_or(core::Ratio{}), 2, core::Round::HalfEven)
                           : feeds::pct_change(*eff, q.prev_close);
    q.drawdown_pct = feeds::pct_change(*eff, hi);
    q.ts_utc_ms = t.ts_utc_ms;
    q.source = feeds::QuoteSource::ShioajiUs;
    q.high_52w_is_live = live;
    if (ext_sess) {
        auto ext_cand = wire_px(field(tick, "ext_close"));
        if (!ext_cand || !ext_cand->is_positive()) ext_cand = price;
        if (ext_cand && ext_cand->is_positive()) {
            q.extended_price = us_quote_px(*ext_cand);
            q.extended_change_pct = feeds::pct_change(*q.extended_price, q.price);
            q.extended_session = *ext_sess;
            q.extended_hours_supported = true;
        }
    }
    q.rth_session_ready = rth_ready;
    q.is_stale = stale;
    q.display_only = non_realtime;
    q.origin = feeds::QuoteOrigin::StreamTick;
    q.is_halted = halted;
    if (!rth_ready && healthy_rth_today(prev_q, now_utc, false)) {
        if (q.is_halted) snap_cache_.at(sym).second = rejected_refresh(*prev_q, true);
        // Deliver fresh extended prices to the UI without replacing the regular-session cache.
        if (ext_sess && !stale && !non_realtime) return q;
        return std::nullopt;
    }
    snap_cache_[sym] = {mono, q};
    return q;
}

std::optional<LiveBookEvent> ShioajiUSBroker::on_bidask(const FeedJson& params) {
    const std::string sym = norm(wire_str(field(params, "code")));
    const FeedJson& ba = field(params, "bidask");
    if (!valid_book_identity(sym, params, ba)) {
        last_book_.erase(sym);
        return std::nullopt;
    }
    const std::int64_t now_utc = deps_.clock.now_utc_ms();
    const UsEventTs ets = parse_us_event_ts(ba, now_utc);
    if (ets.future_reject || ets.primary_ms.value_or(0) > now_utc) return std::nullopt;
    const std::int64_t ts_ms = ets.primary_ms.value_or(0);  // P0-11: NEVER fabricate now_utc!
    if (ts_ms > 0) {
        std::int64_t& last_ts = own_book_ts_[sym];
        if (ts_ms < last_ts) return std::nullopt;
        if (!ets.stale) last_ts = ts_ms;
    }
    if (const auto old = last_book_.find(sym); old != last_book_.end()) old->second.live_login = 0;
    LiveBookEvent ev;
    ev.symbol = sym;
    ev.intraday_odd = false;
    ev.depth_levels = 1;
    ev.ts_utc_ms = ts_ms;
    const auto session = us_session_at(ba, ts_ms);
    ev.session = session.name;
    ev.source = "shioaji_us_l1";
    ev.stale = ets.stale || non_realtime_feed(ba);
    const FeedJson& bp = field(ba, "bid_price");
    const FeedJson& bv = field(ba, "bid_volume");
    const FeedJson& ap = field(ba, "ask_price");
    const FeedJson& av = field(ba, "ask_volume");
    const auto collect = [](const FeedJson& prices, const FeedJson& vols, std::vector<LiveBookLevel>& dst) {
        if (!prices.is_array()) return;
        const std::size_t n = std::min<std::size_t>(prices.size(), market::kBookDepth);
        for (std::size_t i = 0; i < n; ++i) {
            const auto px = pos_px(prices[i]);
            if (!px) continue;
            const std::int64_t vol = (vols.is_array() && i < vols.size()) ? std::max<std::int64_t>(wire_int(vols[i]).value_or(0), 0) : 0;
            dst.push_back(LiveBookLevel{*px, vol, 0});
        }
    };
    collect(bp, bv, ev.bids);
    collect(ap, av, ev.asks);
    if (ev.bids.empty() && ev.asks.empty()) return std::nullopt;
    if (ev.bids.size() > 1 || ev.asks.size() > 1) ev.depth_levels = static_cast<std::uint8_t>(std::max(ev.bids.size(), ev.asks.size()));
    const std::int64_t mono = deps_.clock.now_mono_ms();
    last_ok_mono_ = mono;
    // NEW-P1-03 + P2-15: ONLY regular-session, today's NY date, non-stale books may enter trading last_book_ or renew
    // trading liveness (never "pre", "after", or "overnight"), and record SOURCE-BASED age (mono - src_age)!
    const bool ny_today = ts_ms > 0 && core::to_new_york(ts_ms).local.date == core::to_new_york(now_utc).local.date;
    if (!ev.stale && session.regular() && ny_today) halt_book_.note_symbol_exchange(sym, wire_str(field(ba, "exchange")));
    if (!ev.stale && session.regular() && ny_today && !predates_resume(sym, ts_ms) && !halted_locked(sym) &&
        !ev.bids.empty() && !ev.asks.empty() &&
        trading_mid(ev.bids.front().price, ev.asks.front().price).is_positive()) {
        const std::int64_t src_age_ms = std::max<std::int64_t>(0, now_utc - ts_ms);
        const std::int64_t eff_mono = mono - src_age_ms;
        last_stream_mono_ = eff_mono;
        store_live_book_locked(sym, params, ba, BestBidAsk{ev.bids.front().price, ev.asks.front().price, eff_mono}, ts_ms, now_utc);
    }
    return ev;
}

// CRO-P1-03 + CRO-V-P1-01: decouple US broker quote-channel liveness from per-symbol last-trade timestamps without
// letting non-quote RPCs (list_positions/refresh_trades) or delayed/future quotes self-certify liveness.
std::optional<QuoteLiveness> ShioajiUSBroker::quote_liveness(const std::string& symbol) {
    constexpr std::int64_t kStreamAliveMs = 90'000;
    const std::string sym = norm(symbol);
    QuoteLiveness l;
    const std::int64_t now_mono = deps_.clock.now_mono_ms();
    const std::int64_t now_utc = deps_.clock.now_utc_ms();
    const core::CivilDate today_ny = core::to_new_york(now_utc).local.date;
    bool sym_today = false;
    bool fresh_book = false;
    bool fresh_quote_rpc = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (last_stream_mono_ > 0) l.stream_age_ms = std::max<std::int64_t>(now_mono - last_stream_mono_, 0);
        if (last_quote_rpc_mono_ > 0 && now_mono - last_quote_rpc_mono_ <= kStreamAliveMs) fresh_quote_rpc = true;
        if (const auto bit = last_book_.find(sym); bit != last_book_.end() && bit->second.book_age_ms) {
            const std::int64_t bage = std::max<std::int64_t>(now_mono - *bit->second.book_age_ms, 0);
            if (bage <= kStreamAliveMs && ((bit->second.bid1 && bit->second.bid1->is_positive()) ||
                                           (bit->second.ask1 && bit->second.ask1->is_positive()))) {
                fresh_book = true;
            }
        }
        if (const auto it = snap_cache_.find(sym); it != snap_cache_.end()) {
            const auto& q = it->second.second;
            const std::int64_t cage = std::max<std::int64_t>(now_mono - it->second.first, 0);
            if (cage <= 900'000 && q.rth_session_ready && !q.is_halted && !q.display_only &&
                quote_source_time_valid(q.ts_utc_ms, now_utc) && core::to_new_york(q.ts_utc_ms).local.date == today_ny) {
                sym_today = true;
            }
        }
    }
    l.stream_alive = is_healthy() && ((l.stream_age_ms && *l.stream_age_ms <= kStreamAliveMs) || fresh_book || fresh_quote_rpc);
    l.symbol_session_today = sym_today;
    return l;
}

}  // namespace gt::broker
