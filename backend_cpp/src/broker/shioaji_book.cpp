// GridTrader route C - focused single-symbol order book subscriptions (TW L2 5-level & US L1 BBO) and snapshot L1 hints.
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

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
    const std::string s = core::text::ascii_lower(wire_str(raw.is_object() ? field(raw, "value") : raw));
    if (s.find("pre") != std::string::npos) return "pre";
    if (s.find("after") != std::string::npos || s.find("post") != std::string::npos) return "after";
    if (s.find("overnight") != std::string::npos) return "overnight";
    if (s.find("regular") != std::string::npos) return "regular";
    return {};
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
    f.ts_utc_ms = now_utc_ms;
    const FeedJson& ts = field(snap, "ts");
    if (const auto ns = wire_int(ts); ns && *ns > 0) {
        f.ts_utc_ms = *ns > 1'000'000'000'000'000LL ? *ns / 1'000'000 : (*ns > 1'000'000'000'000LL ? *ns : *ns * 1000);
        f.ts_valid = true;
    } else if (ts.is_string()) {
        if (const auto ms = core::parse_iso8601_utc_ms(ts.get<std::string>(), core::NaiveTz::RejectNaive)) {
            f.ts_utc_ms = *ms;
            f.ts_valid = true;
        }
    }
    bool non_rt = field(snap, "stale").is_boolean() && field(snap, "stale").get<bool>();
    if (const FeedJson& fr = field(snap, "freshness"); !non_rt && fr.is_object()) {
        const auto bad = [](const FeedJson& v) {
            const std::string s = core::text::ascii_lower(wire_str(v.is_object() ? field(v, "value") : v));
            return !s.empty() && s != "realtime";
        };
        non_rt = (field(fr, "stale").is_boolean() && field(fr, "stale").get<bool>()) ||
                 (field(fr, "is_realtime").is_boolean() && !field(fr, "is_realtime").get<bool>()) ||
                 bad(field(fr, "status")) || bad(field(fr, "feed"));
    }
    f.non_realtime = non_rt;
    f.is_stale = non_rt || !f.ts_valid || now_utc_ms - f.ts_utc_ms > kUsSnapshotFreshMs || f.ts_utc_ms - now_utc_ms > kUsSnapshotFreshMs;
    f.extended = us_session_is_extended(snap);
    const auto open = wire_px(field(snap, "open"));
    f.rth_session_ready = open && open->is_positive() && !f.extended && !f.non_realtime;
    const auto tstat = wire_int(field(snap, "tradable_status"));
    f.is_halted = tstat && (*tstat == 2 || *tstat == 3);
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
    if (is_us) ev.session = normalize_us_session(snap);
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
    if (is_us) tr.session = normalize_us_session(tick);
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
    q.prev_close = ref && ref->is_positive() ? feeds::r2(*ref) : (live ? base.prev_close : feeds::r2(*close));
    q.symbol = sym;
    q.price = feeds::r2(*close);
    q.change_pct = core::round_to(feeds::exact_ratio(feeds::number_text(field(snap, "change_rate")).value_or("0"))
                                      .value_or(core::Ratio{}), 2, core::Round::HalfEven);
    q.high_52w = feeds::r2(hi);
    q.low_52w = feeds::r2(lo);
    q.drawdown_pct = feeds::pct_change(*close, hi);
    q.source = feeds::QuoteSource::ShioajiUs;
    q.high_52w_is_live = live;
    q.rth_session_ready = flags.rth_session_ready;
    q.is_halted = flags.is_halted;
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
    std::int64_t g0 = 0;
    bool prev_odd = false, prev_tick_extra = false, prev_odd_extra = false;
    bool has_com = false, has_odd = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        focus_sym_ = code;
        focus_odd_ = intraday_odd;
        if (!is_healthy() || session_id_.empty()) return false;
        if (focus_active_sym_ == code && focus_active_odd_ == intraday_odd) return true;
        sid = session_id_;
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
    std::int64_t g0 = 0;
    bool prev_tick_extra = false, has_tick = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        focus_sym_ = sym;
        if (!is_healthy() || session_id_.empty()) return false;
        if (focus_active_sym_ == sym) return true;
        sid = session_id_;
        g0 = gen_.load();
        prev_sym = focus_active_sym_;
        prev_tick_extra = focus_tick_extra_;
        has_tick = subscribed_.count(sym) != 0;
    }
    const auto sub = [&](const std::string& c, const char* qt, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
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
    if (!r || !field(*r, "snapshots").is_array() || field(*r, "snapshots").empty()) return std::nullopt;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::optional<LiveBookEvent> book_hint;
    auto q = parse_snapshot(code, field(*r, "snapshots")[0], &book_hint);
    if (!q || !q->price.is_positive()) return std::nullopt;
    if (book_hint) snap_book_[code] = *book_hint;
    if (!q->is_stale && book_hint && !book_hint->bids.empty() && !book_hint->asks.empty()) {
        BestBidAsk& cb = common_book_[code];
        cb.bid1 = book_hint->bids.front().price;
        cb.ask1 = book_hint->asks.front().price;
        cb.book_age_ms = deps_.clock.now_mono_ms();
        common_book_day_[code] = today_tw();
    }
    return q;
}

std::optional<feeds::Quote> ShioajiUSBroker::verify_live_snapshot_quote(const std::string& symbol) {
    const std::string sym = norm(symbol);
    if (sym.empty()) return std::nullopt;
    const std::lock_guard<std::mutex> flight(quota_.single_flight(sym));
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        p = session_params();
    }
    quota_.record_snapshot_call(1);
    p["codes"] = FeedJson::array({sym});
    p["region"] = "US";
    auto r = rpc("quote.snapshots", std::move(p));
    if (!r || !field(*r, "snapshots").is_array() || field(*r, "snapshots").empty()) return std::nullopt;
    std::optional<LiveBookEvent> book_hint;
    auto q = parse_snapshot(sym, field(*r, "snapshots")[0], &book_hint);
    if (!q || !q->price.is_positive()) return std::nullopt;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    q->is_halted = q->is_halted || halted_.count(sym) != 0 || market_halted_;
    if (!q->display_only && !q->is_halted) last_quote_rpc_mono_ = deps_.clock.now_mono_ms();
    if (book_hint) snap_book_[sym] = *book_hint;
    if (!q->is_stale && book_hint && !book_hint->bids.empty() && !book_hint->asks.empty()) {
        BestBidAsk bbo;
        bbo.bid1 = book_hint->bids.front().price;
        bbo.ask1 = book_hint->asks.front().price;
        bbo.book_age_ms = deps_.clock.now_mono_ms();
        last_book_[sym] = bbo;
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

bool ShioajiUSBroker::us_tick_spike_passes(const std::string& sym, core::Px eff, core::Px tick_open,
                                           const feeds::Quote* prev_q, std::int64_t mono) {
    core::Px anchor;
    if (const auto bit = last_book_.find(sym); bit != last_book_.end()) {
        const std::int64_t age = mono - bit->second.book_age_ms.value_or(mono);
        if (age >= 0 && age <= kUsSnapshotFreshMs && bit->second.bid1 && bit->second.bid1->is_positive() &&
            bit->second.ask1 && bit->second.ask1->is_positive()) {
            const core::Px bid1 = *bit->second.bid1, ask1 = *bit->second.ask1;
            if (core::checked_mul(eff.raw(), 100) >= core::checked_mul(bid1.raw(), 98) &&
                core::checked_mul(eff.raw(), 100) <= core::checked_mul(ask1.raw(), 102)) {
                spike_candidate_.erase(sym);
                return true;
            }
            anchor = core::Px::from_raw((bid1.raw() + ask1.raw()) / 2);
        }
    }
    if (!anchor.is_positive() && prev_q != nullptr && prev_q->price.is_positive() && !prev_q->is_stale &&
        prev_q->source == feeds::QuoteSource::ShioajiUs) {
        anchor = prev_q->price;
    }
    // REG-P2-02: on the very first tick after connect/reconnect (prev_q == nullptr), anchor against tick.open or cached
    // non-synthetic prev_close so an initial single-tick upward spike cannot bypass 2-print confirmation and poison HWM.
    if (!anchor.is_positive() && tick_open.is_positive()) {
        anchor = tick_open;
    }
    if (!anchor.is_positive()) {
        const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(sym);
        if (base.source != feeds::QuoteSource::Snapshot && !base.is_override) {
            if (base.prev_close.is_positive()) anchor = base.prev_close;
            else if (base.price.is_positive()) anchor = base.price;
        }
    }
    if (!anchor.is_positive()) {
        spike_candidate_.erase(sym);
        return true;
    }
    const std::int64_t diff = eff.raw() >= anchor.raw() ? eff.raw() - anchor.raw() : anchor.raw() - eff.raw();
    if (core::checked_mul(diff, 100) <= core::checked_mul(anchor.raw(), 8)) {
        spike_candidate_.erase(sym);
        return true;
    }
    const std::int8_t side = eff > anchor ? 1 : -1;
    if (const auto cit = spike_candidate_.find(sym); cit != spike_candidate_.end()) {
        const auto& c = cit->second;
        const std::int64_t cdiff = eff.raw() >= c.price.raw() ? eff.raw() - c.price.raw() : c.price.raw() - eff.raw();
        if (mono - c.mono_ms <= 15'000 && c.side == side &&
            core::checked_mul(cdiff, 100) <= core::checked_mul(c.price.raw(), 5)) {
            spike_candidate_.erase(cit);
            return true;
        }
    }
    spike_candidate_[sym] = SpikeCandidate{mono, eff, side};
    return false;
}

std::optional<LiveBookEvent> ShioajiUSBroker::on_bidask(const FeedJson& params) {
    const std::string sym = norm(wire_str(field(params, "code")));
    if (sym.empty()) return std::nullopt;
    const FeedJson& ba = field(params, "bidask");
    if (!ba.is_object()) return std::nullopt;
    auto ts_opt = core::parse_iso8601_utc_ms(wire_str(field(ba, "datetime")), core::NaiveTz::RejectNaive);
    if (!ts_opt) ts_opt = core::parse_iso8601_utc_ms(wire_str(field(ba, "exchange_datetime")), core::NaiveTz::RejectNaive);
    const std::int64_t now_utc = deps_.clock.now_utc_ms();
    // P2-04: reject future-timestamped bidask events before touching own_book_ts_ (never lock out real stream).
    if (ts_opt && (*ts_opt - now_utc > kUsSnapshotFreshMs)) return std::nullopt;
    const std::int64_t ts_ms = ts_opt.value_or(now_utc);
    std::int64_t& last_ts = own_book_ts_[sym];
    if (ts_ms < last_ts) return std::nullopt;
    last_ts = ts_ms;

    LiveBookEvent ev;
    ev.symbol = sym;
    ev.intraday_odd = false;
    ev.depth_levels = 1;
    ev.ts_utc_ms = ts_ms;
    ev.session = normalize_us_session(ba);
    ev.source = "shioaji_us_l1";
    const bool ts_stale = !ts_opt || (now_utc - ts_ms > kUsSnapshotFreshMs);
    bool stale = (field(ba, "stale").is_boolean() && field(ba, "stale").get<bool>()) || ts_stale;
    if (const FeedJson& fr = field(ba, "freshness"); !stale && fr.is_object()) {
        const auto non_rt = [](const FeedJson& v) {
            const std::string s = core::text::ascii_lower(wire_str(v.is_object() ? field(v, "value") : v));
            return !s.empty() && s != "realtime";
        };
        stale = (field(fr, "stale").is_boolean() && field(fr, "stale").get<bool>()) ||
                (field(fr, "is_realtime").is_boolean() && !field(fr, "is_realtime").get<bool>()) ||
                non_rt(field(fr, "status")) || non_rt(field(fr, "feed"));
    }
    ev.stale = stale;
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
    if (!ev.stale) {
        if (ev.session != "pre" && ev.session != "post") last_stream_mono_ = mono;
        BestBidAsk bbo;
        if (!ev.bids.empty()) bbo.bid1 = ev.bids.front().price;
        if (!ev.asks.empty()) bbo.ask1 = ev.asks.front().price;
        bbo.book_age_ms = mono;
        last_book_[sym] = bbo;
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
            if (cage <= 900'000 && q.rth_session_ready && !q.is_halted && !q.display_only && q.ts_utc_ms > 0 &&
                q.ts_utc_ms - now_utc <= kUsSnapshotFreshMs && core::to_new_york(q.ts_utc_ms).local.date == today_ny) {
                sym_today = true;
            }
        }
    }
    l.stream_alive = is_healthy() && ((l.stream_age_ms && *l.stream_age_ms <= kStreamAliveMs) || fresh_book || fresh_quote_rpc);
    l.symbol_session_today = sym_today;
    return l;
}

}  // namespace gt::broker
