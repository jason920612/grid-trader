// GridTrader route C - M4-A pre-submit order guards (see order_guards.hpp).
#include "engine/order_guards.hpp"

#include "broker/quote_safety.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "market/lot.hpp"
#include "market/odd_lot_pricing.hpp"
#include "market/session_us.hpp"
#include "market/tick_size.hpp"

namespace gt::engine {
namespace {

using storage::OrderKind;
using storage::TifType;

[[noreturn]] void refuse(BlockCode code, const std::string& msg) { throw GateBlocked(code, msg); }

constexpr const char* kUnsupportedUsTif = "美股不支援 IOC / FOK 委託（僅支援 DAY 或 ATC），系統不會自動改單，請改選支援的時效條件";

std::string_view tif_name(TifType t) { return storage::enum_name(t); }

bool on_tick(core::Market market, const std::string& symbol, Px price) {
    if (!price.is_positive()) return false;
    const Px tick = market == core::Market::TW ? market::tw_tick_size(price, market::is_tw_etf(symbol)) : market::us_tick_size(price);
    return tick.is_positive() && price.raw() % tick.raw() == 0;
}

bool all_digits(std::string_view s) { return !s.empty() && core::text::all_ascii_digits(s); }

// ^\d{4,6}[A-Z]?$
bool tw_code_shape(std::string_view s) {
    if (s.size() < 4 || s.size() > 7) return false;
    std::string_view digits = s;
    if (s.back() >= 'A' && s.back() <= 'Z') digits = s.substr(0, s.size() - 1);
    return digits.size() >= 4 && digits.size() <= 6 && all_digits(digits);
}

}  // namespace

TwPriceLimitsResult query_tw_price_limits(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW || symbol.empty()) return {};
    if (ctx.profile().paper) return {true, std::nullopt, std::nullopt};
    try {
        const auto [ld, lu] = ctx.broker().get_price_limits(symbol);
        return {true, ld, lu};
    } catch (const std::exception&) {
        return {};
    }
}

std::pair<std::optional<Px>, std::optional<Px>> tw_price_limits(EngineContext& ctx, const std::string& symbol) {
    const TwPriceLimitsResult r = query_tw_price_limits(ctx, symbol);
    return {r.limit_down, r.limit_up};
}

Px round_market_price(EngineContext& ctx, Px price, const std::string& symbol, core::Round direction, bool clamp_limits,
                      std::optional<core::Action> clamp_action) {
    if (ctx.market() == core::Market::TW) {
        market::TwRoundOptions o;
        if (clamp_limits && !symbol.empty()) {
            const auto [ld, lu] = tw_price_limits(ctx, symbol);
            o.limit_down = ld;
            o.limit_up = lu;
        }
        o.clamp_action = clamp_action;
        return market::round_tw_price(price, symbol, direction, o);
    }
    if (!price.is_positive()) return Px{};
    // D02-P3-01: honor US <$1 $0.0001 sub-dollar tick spec (SEC Rule 612) while preserving >=$1 HalfEven 2dp parity.
    if (price < Px::from_units(1)) return market::snap_price(price, core::Market::US, symbol, direction).px();
    return r2(price);
}

Px tw_odd_lot_adjusted_limit(EngineContext& ctx, core::Action action, Shares qty, const std::string& symbol,
                             Px intended_limit, Px common_ref) {
    if (ctx.market() != core::Market::TW || !qty.is_positive() || qty.count() >= Shares::kTwLot || ctx.profile().paper) {
        return intended_limit;
    }
    std::optional<market::OddLotQuote> odd;
    try {
        if (const auto q = ctx.broker().get_odd_lot_quote(symbol)) {
            odd = market::OddLotQuote{q->ask1, q->bid1, q->last, q->ask1_volume, q->bid1_volume, q->book_age_ms, q->trade_age_ms};
        }
    } catch (const std::exception&) {
        odd.reset();
    }
    const auto [ld, lu] = tw_price_limits(ctx, symbol);
    market::OddLotParams params;
    params.require_marketable = true;  // Wave 0 P0-3: never cross-price a passive limit order
    return market::tw_odd_lot_adjusted_limit(action, intended_limit, common_ref, odd, symbol, ld, lu, params);
}

TifType normalize_tif_for_market(core::Market market, TifType tif) {
    if (market == core::Market::TW) {
        switch (tif) {
            case TifType::Rod:
            case TifType::Ioc:
            case TifType::Fok: return tif;
            case TifType::Day: return TifType::Rod;
            case TifType::Atc: throw EngineError("台股不支援 ATC（收盤價）委託，請改用 ROD / IOC / FOK");
        }
        return TifType::Rod;
    }
    switch (tif) {
        case TifType::Day:
        case TifType::Atc: return tif;
        case TifType::Rod: return TifType::Day;
        case TifType::Ioc:
        case TifType::Fok: throw EngineError(kUnsupportedUsTif);
    }
    return TifType::Day;
}

std::string validate_symbol_for_market(core::Market market, const std::string& symbol) {
    const std::string sym(core::text::py_strip(core::text::ascii_upper(symbol)));
    if (sym.empty()) throw EngineError("標的代號不可為空");
    const auto ends_with = [&sym](std::string_view suf) {
        return sym.size() >= suf.size() && sym.compare(sym.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (market == core::Market::TW) {
        std::string clean = sym;
        if (ends_with(".TWO")) {
            clean = sym.substr(0, sym.size() - 4);
        } else if (ends_with(".TW")) {
            clean = sym.substr(0, sym.size() - 3);
        }
        if (!tw_code_shape(clean)) {
            throw EngineError("台股帳號不支援非台股代號「" + sym + "」，請輸入 4~6 碼台股／ETF 代號（如 2330、0050、00878、00679B）");
        }
        return clean;
    }
    std::string base = sym;
    if (ends_with(".TWO")) {
        base = sym.substr(0, sym.size() - 4);
    } else if (ends_with(".TW")) {
        base = sym.substr(0, sym.size() - 3);
    }
    if (tw_code_shape(base)) {
        throw EngineError("美股帳號不支援台股數字代號「" + sym + "」，請切換至台股帳號或輸入美股代號（如 SMH、NVDA、TSM）");
    }
    return sym;
}

void check_order_guards(EngineContext& ctx, const GuardRequest& req, const storage::AppSettings& s,
                        const market::MarketSessionInfo& session) {
    const AccountProfile& prof = ctx.profile();
    const core::BrokerType bt = ctx.broker().broker_type();
    if (bt != ctx.account()) {
        refuse(BlockCode::BrokerMismatch, "券商模式 (" + std::string(core::to_string(bt)) + ") 與作用中帳本 (" +
                                              std::string(core::to_string(ctx.account())) + ") 不一致，已中止下單！");
    }
    if (!prof.paper) {
        bool healthy = false;
        try {
            healthy = ctx.broker().is_healthy();
        } catch (const std::exception&) {
            healthy = false;
        }
        if (!healthy) {
            std::string msg;
            try {
                msg = ctx.broker().get_status().message;
            } catch (const std::exception& e) {
                msg = e.what();
            }
            refuse(BlockCode::BrokerUnhealthy, "券商連線異常或降級（" + msg + "），暫停自動送單與同步且不累進機器人拒單次數");
        }
    }
    if (!req.quantity.is_positive()) refuse(BlockCode::InvalidOrder, "委託股數必須為大於 0 的整數");
    const bool lmt = req.order_type == OrderKind::Lmt;
    if (lmt && !req.limit_price.is_positive()) refuse(BlockCode::InvalidOrder, "限價單（LMT）必須填入大於 0 的限價，不可留空送出");
    const std::string cur(prof.cur());
    if (lmt && !on_tick(ctx.market(), req.symbol, req.limit_price)) {
        refuse(BlockCode::InvalidOrder, "限價 " + cur + fmt4(req.limit_price) + " 不符合" + std::string(prof.market_zh()) +
                                            "最小升降單位（tick），委託未送出");
    }
    bool has_tw_band = false;
    if (prof.tw()) {
        if (req.tif == TifType::Atc) refuse(BlockCode::InvalidOrder, "台股不支援 ATC（收盤價）委託，請改用 ROD / IOC / FOK");
        if (!market::is_valid_tw_order_qty(req.quantity)) {
            refuse(BlockCode::InvalidOrder, "台股單筆委託支援 1~999 股或 1,000 股整數倍（單筆上限 499 張）；目前 " +
                                                fmt_qty(req.quantity) + " 股請分筆送出");
        }
        const bool odd = req.quantity.count() < Shares::kTwLot;
        if (odd && !lmt) refuse(BlockCode::InvalidOrder, "台股盤中零股僅支援限價 ROD 委託，市價單請改用保護限價（未送出）");
        if (odd && (req.tif == TifType::Ioc || req.tif == TifType::Fok)) {
            refuse(BlockCode::InvalidOrder, "台股 " + std::string(tif_name(req.tif)) + " 委託僅支援 1,000 股整數倍（目前 " +
                                                fmt_qty(req.quantity) + " 股）；零股請改用 ROD");
        }
        if (session.is_preopen_auction) {
            // 2026/12/07 TWSE odd-lot reform: whole AND odd ROD limit orders are accepted from 08:30 (first match 09:00)
            if (!lmt) {
                refuse(BlockCode::MarketClosed,
                       "台股盤前（08:30–09:00）集合競價尚無真實成交價：市價委託請等待 09:00 首筆真實成交後再送出，或改用限價 ROD（未送出）");
            }
            if (req.tif != TifType::Rod) {
                refuse(BlockCode::InvalidOrder, "台股 08:30–09:00 盤前集合競價僅接受 ROD 限價委託（未送出）");
            }
        }
        if (lmt) {
            std::pair<std::optional<Px>, std::optional<Px>> band{std::nullopt, std::nullopt};
            try {
                band = ctx.broker().get_price_limits(req.symbol);
            } catch (const std::exception&) {
                if (!prof.paper) {
                    refuse(BlockCode::BrokerUnhealthy,
                           "無法查詢 " + req.symbol + " 今日漲跌停範圍（券商回應異常），為防越界委託已暫停送單（待行情恢復後自動解除）");
                }
            }
            const auto& [ld, lu] = band;
            has_tw_band = ld && lu && ld->is_positive() && lu->is_positive();
            if (has_tw_band && (req.limit_price < *ld || req.limit_price > *lu)) {
                refuse(BlockCode::PriceBand, "限價 NT$" + fmt2(req.limit_price) + " 超出 " + req.symbol + " 今日漲跌停範圍（NT$" +
                                                 fmt2(*ld) + "～NT$" + fmt2(*lu) + "），今日無法成交，委託未送出");
            }
        }
    } else if (prof.shioaji) {
        if (req.action == core::Action::Buy && !lmt) {
            refuse(BlockCode::InvalidOrder, "永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT");
        }
        if (req.tif == TifType::Ioc || req.tif == TifType::Fok) refuse(BlockCode::InvalidOrder, kUnsupportedUsTif);
        if (req.tif == TifType::Atc && !lmt) refuse(BlockCode::InvalidOrder, "永豐美股收盤價委託（ATC）僅支援限價單 LMT");
    }
    if (!prof.paper) {
        // V-P1-05: reject halted securities unconditionally on live/sim, and NEVER silently bypass the ±25% fat-finger
        // collar on stale/unavailable quotes (fallback to prev_close/reference_price, or Fail-Closed if no band/ref).
        feeds::Quote q;
        bool quote_fetched = false;
        try {
            q = ctx.broker().get_quote(req.symbol);
            quote_fetched = true;
        } catch (const std::exception&) {
            quote_fetched = false;
        }
        if (quote_fetched && q.is_halted) {
            refuse(BlockCode::InvalidOrder, req.symbol + " 目前暫停交易，下單閘道已攔截委託（待恢復交易後自動解除）");
        }
        // V-P1-05 + P1-02 + P1-03 + D02-P2-01: reject Synthetic/Snapshot/SimulatedTick/display_only/is_simtrade,
        // require valid ts_utc_ms > 0 and Yahoo RTH session readiness + same-day date on non-paper accounts.
        const bool non_market_quote = !quote_fetched || q.display_only || q.is_simtrade ||
                                      q.origin == feeds::QuoteOrigin::Synthetic ||
                                      q.source == feeds::QuoteSource::Snapshot || q.source == feeds::QuoteSource::SimulatedTick;
        const bool us_shioaji = prof.shioaji && !prof.tw();
        const bool yahoo_rth_ok = q.source != feeds::QuoteSource::Yahoo || !session.is_rth ||
                                  (q.rth_session_ready && q.ts_utc_ms > 0 &&
                                   (session.et_date_str.empty() || quote_market_date(ctx, q.ts_utc_ms) == session.et_date_str));
        const bool source_ok = us_shioaji ? (q.source == feeds::QuoteSource::ShioajiUs &&
                                             (!session.is_rth || q.rth_session_ready) &&
                                             q.extended_session == feeds::ExtendedSession::None &&
                                             feeds::origin_trigger_grade(q.origin))
                                          : (feeds::is_tradable_source(q.source) && yahoo_rth_ok);
        const std::int64_t now_utc = ctx.now_ms();
        const bool ts_fresh = q.ts_utc_ms > 0 &&
                              (us_shioaji ? (now_utc - q.ts_utc_ms <= 60'000 && q.ts_utc_ms - now_utc <= 60'000)
                                          : (now_utc - q.ts_utc_ms <= 900'000 && q.ts_utc_ms - now_utc <= 60'000));
        const auto fresh_mid = [&](bool require_age = false) -> Px {
            try {
                const auto book = ctx.broker().get_best_bid_ask(req.symbol);
                if (book && (!require_age || book->book_age_ms.has_value()) &&
                    book->book_age_ms.value_or(0) <= 60'000 && book->book_age_ms.value_or(0) >= 0)
                    return broker::trading_mid(book->bid1, book->ask1);
            } catch (const std::exception&) {}
            return {};
        };
        Px bbo_mid = fresh_mid();
        Px indep_ref = bbo_mid;
        // CRO-P1-03: decouple US channel liveness from per-symbol last-trade timestamp (thin US stocks > 60s between
        // prints remain tradable up to 15 min when broker quote_liveness or fresh L1 BBO confirms channel health).
        bool us_thin_live = false;
        if (us_shioaji && session.is_rth && !non_market_quote && source_ok && q.rth_session_ready &&
            q.ts_utc_ms > 0 && now_utc - q.ts_utc_ms <= 900'000 && q.ts_utc_ms - now_utc <= 60'000) {
            if (bbo_mid.is_positive()) {
                us_thin_live = true;
            } else {
                try {
                    const auto live = ctx.broker().quote_liveness(req.symbol);
                    us_thin_live = live && live->stream_alive && live->symbol_session_today;
                } catch (const std::exception&) {
                }
            }
        }
        bool tw_disp_live = false;
        if (prof.tw() && session.is_rth && !non_market_quote && source_ok && q.source == feeds::QuoteSource::ShioajiTw &&
            (q.rth_session_ready || q.tw_rth_open_observed) && q.ts_utc_ms > 0 && q.ts_utc_ms - now_utc <= 60'000 &&
            now_utc - q.ts_utc_ms > 900'000 &&
            (session.et_date_str.empty() || quote_market_date(ctx, q.ts_utc_ms) == session.et_date_str)) {
            const std::int64_t tw_max_age = tw_quote_max_age_ms(ctx, req.symbol, session);
            if (tw_max_age > 900'000 && now_utc - q.ts_utc_ms <= tw_max_age) {
                if (bbo_mid.is_positive()) {
                    tw_disp_live = true;
                } else {
                    try {
                        const auto live = ctx.broker().quote_liveness(req.symbol);
                        tw_disp_live = live && live->stream_alive && live->symbol_session_today;
                    } catch (const std::exception&) {
                    }
                }
            }
        }
        const bool q_fresh = (!q.is_stale && ts_fresh) || us_thin_live || tw_disp_live;
        if (!indep_ref.is_positive() && prof.tw()) {
            try {
                if (const auto rp = ctx.broker().get_reference_price(req.symbol); rp && rp->is_positive()) indep_ref = *rp;
            } catch (const std::exception&) {
            }
        }
        if (!indep_ref.is_positive() && !non_market_quote && q.prev_close.is_positive()) indep_ref = q.prev_close;
        // REG-P1-01: when an unfocused symbol (no live BBO) has a StreamTick deviating sharply from prev_close (e.g. US
        // earnings gap >20% MKT / >25% LMT), cross-check against an independent fresh broker snapshot before refusing!
        const auto cross_check_snapshot = [&]() -> bool {
            try {
                const auto snap = ctx.broker().verify_live_snapshot_quote(req.symbol);
                if (!snap) return false;
                if (snap->is_halted) {
                    refuse(BlockCode::InvalidOrder, req.symbol + " 目前暫停交易，下單閘道已攔截委託（待恢復交易後自動解除）");
                }
                if (!snap->price.is_positive() || snap->display_only || snap->is_simtrade ||
                    (us_shioaji && session.is_rth && !snap->rth_session_ready)) return false;
                const bool snap_yahoo_ok =
                    snap->source != feeds::QuoteSource::Yahoo || !session.is_rth ||
                    (snap->rth_session_ready && snap->ts_utc_ms > 0 &&
                     (session.et_date_str.empty() || quote_market_date(ctx, snap->ts_utc_ms) == session.et_date_str));
                const bool snap_src_ok = us_shioaji ? (snap->source == feeds::QuoteSource::ShioajiUs &&
                                                       snap->extended_session == feeds::ExtendedSession::None)
                                                    : (feeds::is_tradable_source(snap->source) && snap_yahoo_ok);
                const auto checked_at = ctx.now_ms();
                if (!snap_src_ok || !broker::quote_source_time_valid(snap->ts_utc_ms, checked_at)) return false;
                const bool aged_us = us_shioaji && checked_at - snap->ts_utc_ms > core::kMsPerMinute;
                Px verified_mid{};
                if (aged_us) {
                    if (!us_thin_live || snap->symbol != req.symbol || snap->ts_utc_ms <= q.ts_utc_ms ||
                        snap->origin != feeds::QuoteOrigin::Snapshot ||
                        snap->is_override || q.is_override || !broker::valid_rth_today(&q, checked_at, false) ||
                        !broker::valid_rth_today(&*snap, checked_at, false) ||
                        !market::us_market_session(checked_at).is_rth) return false;
                    // Recheck after the RPC. Replaying the same print over HTTP cannot confirm a gap.
                    verified_mid = fresh_mid(true);
                    if (!verified_mid.is_positive()) {
                        const auto live = ctx.broker().quote_liveness(req.symbol);
                        if (!live || !live->stream_alive || !live->symbol_session_today) return false;
                    } else {
                        const auto d = q.price.raw() >= verified_mid.raw() ? q.price.raw() - verified_mid.raw()
                                                                          : verified_mid.raw() - q.price.raw();
                        if (core::checked_mul(d, 100) > core::checked_mul(verified_mid.raw(), 8)) return false;
                    }
                } else if (snap->is_stale) {
                    return false;
                }
                const std::int64_t sd =
                    q.price.raw() >= snap->price.raw() ? q.price.raw() - snap->price.raw() : snap->price.raw() - q.price.raw();
                const bool agrees = core::checked_mul(sd, 100) <= core::checked_mul(snap->price.raw(), 8);
                if (aged_us && !agrees) return false;
                indep_ref = snap->price;
                bbo_mid = aged_us ? verified_mid : fresh_mid();
                return agrees;
            } catch (const GateBlocked&) {
                throw;
            } catch (const std::exception&) {
                return false;
            }
        };
        const auto check_collar = [&](Px ref_px) {
            if (req.action == core::Action::Buy && core::checked_mul(req.limit_price.raw(), 4) > core::checked_mul(ref_px.raw(), 5)) {
                refuse(BlockCode::PriceBand,
                       "買進限價 " + cur + fmt2(req.limit_price) + " 高於 " + req.symbol + " 參考市價 " + cur + fmt2(ref_px) +
                           " 逾 25%（下單閘道防胖手指保護），委託未送出");
            }
            if (req.action == core::Action::Sell && core::checked_mul(req.limit_price.raw(), 4) < core::checked_mul(ref_px.raw(), 3)) {
                refuse(BlockCode::PriceBand,
                       "賣出限價 " + cur + fmt2(req.limit_price) + " 低於 " + req.symbol + " 參考市價 " + cur + fmt2(ref_px) +
                           " 逾 25%（下單閘道防胖手指保護），委託未送出");
            }
        };
        if (lmt) {
            Px collar_ref;
            if (!non_market_quote && q.price.is_positive() && source_ok && q_fresh) {
                collar_ref = q.price;
            } else if (!non_market_quote && q.prev_close.is_positive()) {
                collar_ref = q.prev_close;
            } else if (indep_ref.is_positive()) {
                collar_ref = indep_ref;
            }
            // P1-03 + REG-P1-01: cross-check sharp StreamTick moves against live BBO or fresh broker snapshot.
            if (bbo_mid.is_positive() && collar_ref.is_positive()) {
                const std::int64_t d = collar_ref.raw() >= bbo_mid.raw() ? collar_ref.raw() - bbo_mid.raw() : bbo_mid.raw() - collar_ref.raw();
                if (core::checked_mul(d, 10) > bbo_mid.raw()) collar_ref = bbo_mid;
            } else if (!bbo_mid.is_positive() && feeds::origin_trigger_grade(q.origin) && indep_ref.is_positive() &&
                       collar_ref == q.price) {
                const std::int64_t d = q.price.raw() >= indep_ref.raw() ? q.price.raw() - indep_ref.raw() : indep_ref.raw() - q.price.raw();
                if (core::checked_mul(d, 4) > indep_ref.raw() && !cross_check_snapshot()) {
                    collar_ref = indep_ref;
                }
            }
            if (collar_ref.is_positive()) {
                check_collar(collar_ref);
                if (bbo_mid.is_positive() && bbo_mid != collar_ref) check_collar(bbo_mid);
            } else if (!has_tw_band) {
                refuse(BlockCode::BrokerUnhealthy,
                       req.symbol + " 即時報價暫時無法取得或缺少市場基準價，無法驗證防胖手指上限，委託未送出（待行情恢復後自動解除）");
            }
        } else {
            if (non_market_quote || !source_ok || !q_fresh || !q.price.is_positive()) {
                refuse(BlockCode::BrokerUnhealthy,
                       req.symbol + " 暫無有效即時市場報價，為保護成交價已暫停市價單（待行情恢復後自動解除，或請改用限價單 LMT）");
            }
            if (req.action == core::Action::Sell) {
                if (bbo_mid.is_positive() && core::checked_mul(q.price.raw(), 100) < core::checked_mul(bbo_mid.raw(), 92)) {
                    refuse(BlockCode::PriceBand,
                           req.symbol + " 即時成交價 " + cur + fmt2(q.price) + " 異常低於最佳買賣中價 " + cur + fmt2(bbo_mid) +
                               " 逾 8%（疑似插針），市價賣單已攔截（未送出）");
                }
                if (!bbo_mid.is_positive() && feeds::origin_trigger_grade(q.origin) && indep_ref.is_positive() &&
                    core::checked_mul(q.price.raw(), 100) < core::checked_mul(indep_ref.raw(), 80)) {
                    if (!cross_check_snapshot()) {
                        refuse(BlockCode::PriceBand,
                               req.symbol + " 即時串流價 " + cur + fmt2(q.price) + " 較獨立基準 " + cur + fmt2(indep_ref) +
                                   " 暴跌逾 20% 且未獲獨立盤口／快照交叉確認，市價賣單已攔截（防單筆插針誤觸停損）");
                    }
                    if (bbo_mid.is_positive() && core::checked_mul(q.price.raw(), 100) < core::checked_mul(bbo_mid.raw(), 92)) {
                        refuse(BlockCode::PriceBand,
                               req.symbol + " 即時成交價 " + cur + fmt2(q.price) + " 異常低於最佳買賣中價 " + cur + fmt2(bbo_mid) +
                                   " 逾 8%（疑似插針），市價賣單已攔截（未送出）");
                    }
                }
            }
        }
    }
    if (!req.bypass_session && ctx.must_queue_for_rth(session, s)) {
        refuse(BlockCode::MarketClosed, "送單前市場已收盤，委託未送出，請重新確認後改為預約開盤");
    }
}

std::optional<broker::BrokerOrderResult> closing_auction_block(EngineContext& ctx, OrderKind order_type, TifType tif,
                                                               const market::MarketSessionInfo& session, bool market_reprice) {
    if (ctx.market() != core::Market::TW || !session.is_closing_auction) return std::nullopt;
    if (order_type != OrderKind::Mkt && !market_reprice && !immediate_tif(tif)) return std::nullopt;
    broker::BrokerOrderResult r;
    r.status = broker::OrderOutcome::Rejected;
    r.message = "台股 13:25–13:30 收盤集合競價期間禁止市價／IOC／FOK 委託（未送出），請改用 ROD 限價";
    r.error_code = broker::BrokerErrorCode::ClosingAuctionRestricted;
    return r;
}

}  // namespace gt::engine
