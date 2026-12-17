// Wave R14 Financial Engine, Affirmative Ownership, Transfer Checkpoints, Manual Resolution & Reversal suite (Round 12 + AG R12):
//   R12-03 (P0: undated/incomplete terminal echo never suppresses Kill Switch, never terminalizes or clears identity_conflict or stamps seen_working)
//   R12-05 (P1: MarkCancelled reconciles broker fill on terminal Cancelled & rejects "未成交結案"; offline MarkCancelled records unverified note)
//   R12-11 (P1: transfer checkpoint enables exact HalfEven witness +$0.01 realized & $100.01 basis; missing checkpoint quarantines cleanly)
//   R12-12 + NEW-R12-P1-1 (P1: fee-only full-qty MarkFilled; TWO full MarkFilled -> reverse -> MarkFilled -> reverse cycles succeed!)
//   R12-14 (P1: full-qty ETF MarkFilled persists Filled BEFORE basket refresh & captures post-refresh post_bot_json)
//   R12-15 (P2: strict v3 reversal rejects missing delta fields, 1-cent mismatch, non-conserving cash delta, arbitrary pre_kv key)
//   R12-16 (P2: BrokerCancelOutcome::NotDispatched propagates broker_cancel_sent=false through request_cancel & kill sweep)
//   R12-21 (P3: NonPosDeltaRollback defers save_pools cash_epoch & cash_backoff_until mutation until commit — unchanged on rollback!)
//   NEW-R12-P3-3 (P3: reconcile_unknown_orders uses trade_date_ymd fallback & skips identity_conflict / deal_conflict rows)
#include "m4b_support.hpp"

#include "engine/bot_lifecycle.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/unknown_orders.hpp"

#include <string>
#include <vector>

using namespace gt;
using namespace gt::broker;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;

namespace {

storage::OrderRecord mk_ord14(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                              Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted,
                              storage::LegType lt = storage::LegType::Spot, std::optional<std::string> bot_id = std::nullopt,
                              std::int64_t leg_idx = -1, std::int64_t cyc = 1,
                              std::optional<std::string> date_ov = std::nullopt) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.bot_id = std::move(bot_id);
    o.leg_type = lt;
    o.leg_index = leg_idx;
    o.cycle_count = cyc;
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Day;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    const std::string d = date_ov.value_or(e.ctx->session().et_date_str);
    o.submitted_et_date = d;
    o.effective_et_date = d;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    e.ledger->save_order(o);
    return o;
}

void seed_cash14(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

void zero_us_fees14(m4a::Env& e) {
    e.settings.fee_rate_pct = Ratio{};
    e.settings.overflow_fee_rate_pct = Ratio{};
    e.settings.overflow_min_fee_usd = Money{};
    e.settings.taf_fee_per_share_usd = Ratio{};
    e.settings.taf_max_fee_usd = Money{};
    e.settings.sec_fee_rate_per_million = Ratio{};
}

BrokerTradeStatus mk_st14(const std::string& bid, const std::string& sym, Action a, std::int64_t oq, std::int64_t fq,
                          const char* avg_px, TradeStatus st, std::optional<std::int64_t> dt_ms,
                          bool tentative = false, bool fallback_avg = false) {
    BrokerTradeStatus u;
    u.broker_order_id = bid;
    u.symbol = sym;
    u.action = a;
    u.has_action = true;
    u.order_qty = Shares::of(oq);
    u.filled_qty = Shares::of(fq);
    if (avg_px != nullptr) u.avg_fill_price = px(avg_px);
    if (avg_px && !tentative && !fallback_avg) u.exact_avg_fill_price = m4a::ratio(avg_px);
    u.status = st;
    u.order_datetime_ms = dt_ms;
    u.price_is_tentative = tentative;
    u.avg_price_is_fallback = fallback_avg;
    return u;
}

}  // namespace

TEST_SUITE("native_shioaji_r12_wave14_engine") {

TEST_CASE("W14-E1: R12-03 affirmative ownership; NEW-R12-P3-3 unknown trade_date_ymd & conflict skip; R12-16 NotDispatched") {
    // 1. R12-03 (P0): undated terminal Cancelled echo neither suppresses Kill Switch list_cancellable_orders,
    //    nor terminalizes open order, nor clears identity_conflict, nor stamps seen_working!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        (void)mk_ord14(e, "ord-r1203-ks", "KS-UND", "NVDA", Action::Buy, 5, "100.00", OrderStatus::NeedsReview);
        e.mock->statuses["KS-UND"] = mk_st14("KS-UND", "NVDA", Action::Buy, 5, 0, nullptr, TradeStatus::Cancelled, std::nullopt);
        engine::Json unv = engine::Json::array();
        const auto cands = engine::list_cancellable_orders(*e.ctx, std::nullopt, &unv);
        bool kept = false;
        for (const auto& c : cands) {
            if (c.id == "ord-r1203-ks") kept = true;
        }
        CHECK(kept);  // undated terminal row MUST NOT suppress Kill Switch cancellation!

        // Undated Cancelled echo on Submitted order MUST quarantine to NeedsReview (never terminalize!)
        (void)mk_ord14(e, "ord-r1203-sub", "SUB-UND", "AAPL", Action::Buy, 4, "150.00", OrderStatus::Submitted);
        const auto ev_t = engine::process_single_order_update(
            *e.ctx, mk_st14("SUB-UND", "AAPL", Action::Buy, 4, 0, nullptr, TradeStatus::Cancelled, std::nullopt));
        REQUIRE(ev_t.has_value());
        CHECK(ev_t->type == "order_needs_review");
        CHECK(e.ledger->get_order_by_id("ord-r1203-sub")->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("identity_conflict:ord-r1203-sub").has_value());

        // Undated working echo MUST NOT clear NeedsReview / identity_conflict OR stamp seen_working!
        (void)engine::process_single_order_update(
            *e.ctx, mk_st14("SUB-UND", "AAPL", Action::Buy, 4, 0, nullptr, TradeStatus::Submitted, std::nullopt));
        CHECK(e.ledger->get_order_by_id("ord-r1203-sub")->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("identity_conflict:ord-r1203-sub").has_value());

        const auto o_sw = mk_ord14(e, "ord-r1203-sw", "SW-UND", "MSFT", Action::Buy, 3, "200.00",
                                   OrderStatus::Submitted, storage::LegType::Spot, std::nullopt, 0);
        REQUIRE(engine::intent_seen_tracked(*e.ctx, o_sw));
        e.mock->statuses["SW-UND"] = mk_st14("SW-UND", "MSFT", Action::Buy, 3, 0, nullptr, TradeStatus::Submitted, std::nullopt);
        const auto key = std::string(engine::kIntentSeenWorkingPrefix) + o_sw.id;
        (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK_FALSE(e.ledger->get_kv(key).has_value());
        e.mock->statuses["SW-UND"].order_datetime_ms = e.clock.now_utc_ms();
        (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK(e.ledger->get_kv(key).has_value());
    }

    // 2. NEW-R12-P3-3: reconcile_unknown_orders uses trade_date_ymd fallback for cross-day recycled ID disambiguation
    //    AND skips identity_conflict / deal_conflict rows!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-15", 10, 0), false);
        // Prior-day terminal order sharing recycled broker_order_id "U-REC"
        (void)mk_ord14(e, "ord-yday-rec", "U-REC", "2330", Action::Buy, 1000, "600.00", OrderStatus::Cancelled,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
        auto unk = mk_ord14(e, "ord-unk-ymd", "", "2330", Action::Buy, 1000, "600.00", OrderStatus::Unknown);
        const std::string tag = broker::tw_order_custom_field(unk.id);
        BrokerTradeStatus bad_conf = mk_st14("U-BAD", "2330", Action::Buy, 1000, 0, nullptr, TradeStatus::Submitted, std::nullopt);
        bad_conf.limit_price = px("600.00"); bad_conf.trade_date_ymd = "2026-12-15";
        bad_conf.custom_field = tag; bad_conf.identity_conflict = true;
        BrokerTradeStatus good_ymd = mk_st14("U-REC", "2330", Action::Buy, 1000, 0, nullptr, TradeStatus::Submitted, std::nullopt);
        good_ymd.limit_price = px("600.00"); good_ymd.trade_date_ymd = "2026-12-15";
        good_ymd.custom_field = tag;
        e.mock->all_trades = {bad_conf, good_ymd};
        (void)engine::reconcile_unknown_orders(*e.ctx, false);
        const auto after = e.ledger->get_order_by_id("ord-unk-ymd");
        REQUIRE(after.has_value());
        CHECK(after->broker_order_id == "U-REC");
        CHECK(after->status == OrderStatus::Submitted);
    }

    // 3. R12-16: CancelDispatchState::NotDispatched propagates broker_cancel_sent=false through request_cancel & kill sweep!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        (void)mk_ord14(e, "ord-nd16", "B-ND16", "AAPL", Action::Buy, 5, "150.00", OrderStatus::Submitted);
        e.mock->statuses["B-ND16"] = mk_st14("B-ND16", "AAPL", Action::Buy, 5, 0, nullptr, TradeStatus::Submitted, ny("2026-12-15", 10, 0));
        e.mock->cancel_result = {false, "local identity mismatch refused"};
        e.mock->cancel_dispatch_override = CancelDispatchState::Unsent;
        const auto cr = engine::request_cancel_order(*e.ctx, "ord-nd16", "manual cancel");
        CHECK(cr.failed);
        CHECK_FALSE(cr.broker_cancel_sent);
        CHECK_FALSE(cr.broker_cancel_outcome_unknown);
        const auto ks = engine::emergency_cancel_all_open_orders(*e.ctx, "kill test");
        CHECK(ks["failed"].get<std::int64_t>() >= 1);
        CHECK(ks["failed_details"][0]["error"].get<std::string>().find("已直接向券商送出撤單") == std::string::npos);
        e.mock->cancel_dispatch_override.reset();
    }
}

TEST_CASE("W14-E2: R12-05 MarkCancelled broker fill check; R12-11 transfer HalfEven witness; R12-21 deferred cash_epoch") {
    // 1. R12-05 (P1): MarkCancelled reconciles terminal Cancelled broker fill & refuses "未成交結案"; offline records explicit flag!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "10000.00");
        (void)mk_ord14(e, "ord-mc-fill", "B-MCF", "NVDA", Action::Buy, 10, "100.00", OrderStatus::NeedsReview);
        auto st_part = mk_st14("B-MCF", "NVDA", Action::Buy, 10, 4, "100.00", TradeStatus::Cancelled, ny("2026-12-15", 10, 0));
        st_part.deals_qty = Shares::of(4); st_part.exact_cum_gross = money("400.00"); st_part.exact_cum_value = money("400.00");
        e.mock->statuses["B-MCF"] = st_part;

        engine::ReviewRequest req;
        req.order_id = "ord-mc-fill";
        req.action = engine::ReviewAction::MarkCancelled;
        req.note = "try cancel";
        CHECK_THROWS_AS((void)engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        // The 4-sh fill MUST have been reconciled into ledger before refusing "未成交結案"!
        const auto o_after = e.ledger->get_order_by_id("ord-mc-fill");
        REQUIRE(o_after.has_value());
        CHECK(o_after->filled_quantity == Shares::of(4));
        CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(4));

        // Offline broker lookup (nullopt) -> allows MarkCancelled with explicit broker_verified_unfilled=false & note!
        (void)mk_ord14(e, "ord-mc-off", "B-MCOFF", "MSFT", Action::Buy, 5, "100.00", OrderStatus::NeedsReview);
        engine::ReviewRequest req_off;
        req_off.order_id = "ord-mc-off";
        req_off.action = engine::ReviewAction::MarkCancelled;
        const auto res_off = engine::resolve_review_order(*e.ctx, req_off);
        CHECK(res_off.value("ok", false));
        CHECK_FALSE(res_off.value("broker_verified_unfilled", true));
        CHECK(e.ledger->get_order_by_id("ord-mc-off")->note.find("離線人工覆寫") != std::string::npos);
    }

    // 2. R12-11 (P1) exact Codex witness: bot holds 1 sh basis $100.02 -> transfer_bot_shares_to_manual ->
    //    tentative buy 1 sh @ $100.00 -> sell 1 sh @ $110.00 -> correct buy to $99.99 ->
    //    realized PnL increases by EXACTLY +$0.01 (HalfEven($100.005)=$100.00 vs $100.01) & remaining 1 sh basis == $100.01!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "10000.00");
        storage::BotConfig b;
        b.id = "bot-xfer"; b.name = "XferBot"; b.symbol = "NVDA";
        b.strategy_type = storage::StrategyType::WideGrid; b.status = core::BotStatus::Holding;
        b.budget_usd = money("1000.00"); b.total_shares = Shares::of(1);
        b.avg_cost = px("100.02"); b.total_cost_basis = money("100.02");
        (void)e.ledger->save_bot(b, e.ctx->now_iso());
        (void)engine::transfer_bot_shares_to_manual(*e.ctx, "bot-xfer");
        CHECK(e.ledger->get_kv("manual_transfer_ckpt:NVDA").has_value());

        (void)mk_ord14(e, "ord-x-b", "B-XB", "NVDA", Action::Buy, 1, "100.00");
        auto ub = mk_st14("B-XB", "NVDA", Action::Buy, 1, 1, "100.00", TradeStatus::Filled, ny("2026-12-15", 10, 1), true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, ub, money("0.00")).has_value());

        (void)mk_ord14(e, "ord-x-s", "B-XS", "NVDA", Action::Sell, 1, "110.00");
        auto us = mk_st14("B-XS", "NVDA", Action::Sell, 1, 1, "110.00", TradeStatus::Filled, ny("2026-12-15", 10, 2), false, false);
        us.deals_qty = Shares::of(1); us.exact_cum_gross = money("110.00"); us.exact_cum_value = money("110.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, us, money("0.00")).has_value());
        const Money pnl_before = e.ledger->total_manual_realized_pnl();
        CHECK(pnl_before == money("9.99"));  // $110.00 - $100.01

        auto uc = mk_st14("B-XB", "NVDA", Action::Buy, 1, 1, "99.99", TradeStatus::Filled, ny("2026-12-15", 10, 3), false, false);
        uc.deals_qty = Shares::of(1); uc.exact_cum_gross = money("99.99"); uc.exact_cum_value = money("99.99");
        REQUIRE(engine::process_single_order_update(*e.ctx, uc, money("0.00")).has_value());
        CHECK(e.ledger->total_manual_realized_pnl() == pnl_before + money("0.01"));
        CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("100.01"));

        // Fail-closed negative check: upgraded/legacy ledger with existing fill (spot_seed='null') + unbacked extra shares
        // and intervening sell CANNOT prove provenance -> MUST quarantine cleanly!
        (void)mk_ord14(e, "ord-no-b", "B-NB", "AMD", Action::Buy, 1, "100.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, mk_st14("B-NB", "AMD", Action::Buy, 1, 1, "100.00", TradeStatus::Filled, ny("2026-12-15", 10, 1), true, true)).has_value());
        // Inject unbacked opening/extra position AFTER existing execution when no spot_seed existed (upgraded ledger case)
        e.ledger->delete_kv("spot_seed:AMD");
        storage::ManualPosition raw_open;
        raw_open.symbol = "AMD"; raw_open.shares = Shares::of(2); raw_open.avg_cost = px("100.02"); raw_open.total_cost_basis = money("200.04");
        e.ledger->save_manual_position(raw_open, e.ctx->now_iso());
        (void)mk_ord14(e, "ord-no-s", "B-NS", "AMD", Action::Sell, 1, "110.00");
        auto us2 = mk_st14("B-NS", "AMD", Action::Sell, 1, 1, "110.00", TradeStatus::Filled, ny("2026-12-15", 10, 2), false, false);
        us2.deals_qty = Shares::of(1); us2.exact_cum_gross = money("110.00"); us2.exact_cum_value = money("110.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, us2).has_value());
        auto uc2 = mk_st14("B-NB", "AMD", Action::Buy, 1, 1, "99.99", TradeStatus::Filled, ny("2026-12-15", 10, 3), false, false);
        uc2.deals_qty = Shares::of(1); uc2.exact_cum_gross = money("99.99"); uc2.exact_cum_value = money("99.99");
        (void)engine::process_single_order_update(*e.ctx, uc2);
        CHECK(e.ledger->get_order_by_id("ord-no-b")->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_order_by_id("ord-no-b")->tentative_fill_price);
    }

    // 3. R12-21 (P3): NonPosDeltaRollback MUST leave ctx.balance().cash_epoch & cash_backoff_until unchanged!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "20000.00");
        (void)mk_ord14(e, "ord-rb21", "B-RB21", "NVDA", Action::Buy, 100, "100.00");
        REQUIRE(engine::process_single_order_update(
                    *e.ctx, mk_st14("B-RB21", "NVDA", Action::Buy, 100, 50, "100.00", TradeStatus::PartiallyFilled,
                                    ny("2026-12-15", 10, 0), true, true))
                    .has_value());
        e.ctx->balance().cash_backoff_until[{"comp-1", 0}] = e.ctx->mono_ms() + 60'000;
        const std::uint64_t ep_before = e.ctx->balance().cash_epoch;
        auto u_bad = mk_st14("B-RB21", "NVDA", Action::Buy, 100, 60, "96.6667", TradeStatus::PartiallyFilled,
                             ny("2026-12-15", 10, 1), false, false);
        u_bad.deals_qty = Shares::of(50); u_bad.exact_cum_gross = money("5800.00"); u_bad.exact_cum_value = money("5800.00");
        u_bad.deals = {BrokerDeal{Shares::of(50), px("120.00"), ratio("120"), "1", 1000, 0, ratio("50")}};
        (void)engine::process_single_order_update(*e.ctx, u_bad);
        CHECK(e.ledger->get_order_by_id("ord-rb21")->status == OrderStatus::NeedsReview);
        CHECK(e.ctx->balance().cash_epoch == ep_before);
        CHECK(e.ctx->balance().cash_backoff_until.count({"comp-1", 0}) == 1U);
    }
}

TEST_CASE("W14-E3: R12-12/NEW-R12-P1-1 fee-only & 2-cycle reversal; R12-14 ETF Filled-before-refresh; R12-15 strict v3") {
    // 1. R12-12 + NEW-R12-P1-1: fee-only full-qty MarkFilled applies exact fee; TWO complete MarkFilled <-> reverse cycles succeed!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "5000.00");
        (void)mk_ord14(e, "ord-2cyc", "B-2CYC", "MSFT", Action::Buy, 10, "100.00");
        REQUIRE(engine::process_single_order_update(
                    *e.ctx, mk_st14("B-2CYC", "MSFT", Action::Buy, 10, 10, "100.00", TradeStatus::Filled,
                                    ny("2026-12-15", 10, 0), true, true))
                    .has_value());
        auto oq = *e.ledger->get_order_by_id("ord-2cyc");
        oq.status = OrderStatus::NeedsReview;
        e.ledger->save_order(oq);
        const Money cash0 = e.ctx->pools().broker_cash_usd;

        // Cycle 1: fee-only full-qty MarkFilled (no fill_price, fee=$2.50 vs prior $0.01 min fee -> delta -$2.49)!
        engine::ReviewRequest r1;
        r1.order_id = "ord-2cyc"; r1.action = engine::ReviewAction::MarkFilled;
        r1.fee = money("2.50"); r1.note = "補登手續費";
        const auto res1 = engine::resolve_review_order(*e.ctx, r1);
        CHECK(res1["order"]["status"] == "filled");
        CHECK(e.ledger->get_order_by_id("ord-2cyc")->booked_fee_usd == money("2.50"));
        CHECK(e.ledger->get_order_by_id("ord-2cyc")->notional_usd == money("1000.00"));
        CHECK(e.ctx->pools().broker_cash_usd == cash0 - money("2.49"));

        // Reverse Cycle 1 -> restores cash0 & sets manual_fill_reversed=true
        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-2cyc", "rev1", engine::review_revision(*e.ctx->db().get_order_by_id("ord-2cyc"))).value("ok", false));
        CHECK(e.ctx->pools().broker_cash_usd == cash0);
        CHECK(e.ledger->get_order_by_id("ord-2cyc")->manual_fill_reversed);

        // Cycle 2: second price-only MarkFilled MUST clear manual_fill_reversed so second reverse_manual_fill succeeds!
        engine::ReviewRequest r2;
        r2.idempotency_key = "fresh-review-cycle2";
        r2.expected_revision = engine::review_revision(*e.ledger->get_order_by_id("ord-2cyc"));
        r2.order_id = "ord-2cyc"; r2.action = engine::ReviewAction::MarkFilled;
        r2.fill_price = px("99.00"); r2.fee = money("1.00"); r2.note = "第二次核價";
        const auto res2 = engine::resolve_review_order(*e.ctx, r2);
        CHECK(res2["order"]["status"] == "filled");
        CHECK_FALSE(e.ledger->get_order_by_id("ord-2cyc")->manual_fill_reversed);
        CHECK(e.ctx->pools().broker_cash_usd == cash0 + money("9.01"));

        // Reverse Cycle 2 -> MUST SUCCEED!
        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-2cyc", "rev2", engine::review_revision(*e.ctx->db().get_order_by_id("ord-2cyc"))).value("ok", false));
        CHECK(e.ctx->pools().broker_cash_usd == cash0);
        CHECK(e.ledger->get_order_by_id("ord-2cyc")->status == OrderStatus::NeedsReview);
    }

    // 2. R12-14 (P1): already-100%-filled ETF bot constituent order resolved via MarkFilled persists Filled BEFORE basket refresh!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "50000.00");
        e.mock->quotes["NVDA"] = px("100.00");
        e.mock->quotes["AVGO"] = px("200.00");
        engine::etf::CreateEtfRequest er;
        er.ticker = "DUO-ETF"; er.name = "雙股自組";
        er.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
        const std::string etf_id = engine::etf::create_custom_etf(*e.ctx, er)["id"].get<std::string>();
        engine::CreateBotRequest br;
        br.custom_etf_id = etf_id; br.budget_usd = money("10000.00"); br.reference_high = px("100.00");
        br.buy_drops_pct = {ratio("0"), ratio("10"), ratio("20")};
        auto bot = engine::create_bot(*e.ctx, *e.gw, br).bot;
        bot.tranches[0].status = core::TrancheStatus::Submitted;
        bot.tranches[0].etf_basket_id = "bsk-14";
        bot.tranches[0].etf_fired_date = "2026-12-15";
        storage::EtfBasketLeg leg1, leg2;
        leg1.symbol = "NVDA"; leg1.planned_shares = Shares::of(10); leg1.filled_shares = Shares::of(10);
        leg2.symbol = "AVGO"; leg2.planned_shares = Shares::of(5); leg2.filled_shares = Shares::of(5);
        bot.tranches[0].etf_legs = {leg1, leg2};
        (void)e.ledger->save_bot(bot, e.ctx->now_iso());

        auto o0 = mk_ord14(e, "ord-etf14", "B-ETF14", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted,
                           storage::LegType::Tranche, bot.id, 0, 1);
        o0.etf_basket_id = "bsk-14";
        e.ledger->save_order(o0);
        REQUIRE(engine::process_single_order_update(
                    *e.ctx, mk_st14("B-ETF14", "NVDA", Action::Buy, 10, 10, "100.00", TradeStatus::Filled,
                                    ny("2026-12-15", 10, 0), true, true))
                    .has_value());
        auto oe = *e.ledger->get_order_by_id("ord-etf14");
        oe.status = OrderStatus::NeedsReview;
        e.ledger->save_order(oe);
        auto bq = *e.ledger->get_bot(bot.id);
        bq.tranches[0].status = core::TrancheStatus::Unknown;
        (void)e.ledger->save_bot(bq, e.ctx->now_iso());

        engine::ReviewRequest rq;
        rq.order_id = "ord-etf14"; rq.action = engine::ReviewAction::MarkFilled; rq.fill_price = px("98.00");
        const auto res = engine::resolve_review_order(*e.ctx, rq);
        CHECK(res["order"]["status"] == "filled");
        const auto b_after = *e.ledger->get_bot(bot.id);
        CHECK(b_after.tranches[0].status == core::TrancheStatus::Filled);
        // Verify captured post_bot_json matches the post-refresh bot (so reversal is clean!)
        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-etf14", "undo etf", engine::review_revision(*e.ctx->db().get_order_by_id("ord-etf14"))).value("ok", false));
        CHECK(e.ledger->get_order_by_id("ord-etf14")->status == OrderStatus::NeedsReview);
    }

    // 3. R12-15 (P2): strict v3 reversal rejects missing delta fields, 1-cent fill mismatch, non-conserving cash delta, & arbitrary pre_kv key!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees14(e);
        seed_cash14(e, "10000.00");
        (void)mk_ord14(e, "ord-v3s", "B-V3S", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted);
        auto u1 = mk_st14("B-V3S", "NVDA", Action::Buy, 10, 5, "100.00", TradeStatus::PartiallyFilled, ny("2026-12-15", 10, 0));
        u1.deals_qty = Shares::of(5); u1.exact_cum_gross = money("500.00"); u1.exact_cum_value = money("500.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        auto oq = *e.ledger->get_order_by_id("ord-v3s");
        oq.status = OrderStatus::NeedsReview;
        e.ledger->save_order(oq);

        engine::ReviewRequest rq;
        rq.order_id = "ord-v3s"; rq.action = engine::ReviewAction::MarkFilled; rq.fill_price = px("100.00");
        REQUIRE(engine::resolve_review_order(*e.ctx, rq).value("ok", false));
        const auto good = engine::Json::parse(*e.ledger->get_order_by_id("ord-v3s")->manual_fill_snapshot_json);
        auto save_bad = [&](const engine::Json& j) {
            auto cur = *e.ledger->get_order_by_id("ord-v3s");
            cur.manual_fill_snapshot_json = j.dump();
            e.ledger->save_order(cur);
        };

        // (a) Missing delta_broker_cash_usd MUST reject!
        { auto b = good; b.erase("delta_broker_cash_usd"); save_bad(b);
          CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-v3s", "t", engine::review_revision(*e.ctx->db().get_order_by_id("ord-v3s"))), engine::EngineError); }
        // (b) 1-cent mismatch in pre_order_fills sum MUST reject!
        { auto b = good; b["pre_order_fills"][0]["notional_usd"] = 500.01; save_bad(b);
          CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-v3s", "t", engine::review_revision(*e.ctx->db().get_order_by_id("ord-v3s"))), engine::EngineError); }
        // (c) Non-conserving delta_broker_cash_usd (+1 cent) MUST reject!
        { auto b = good; b["delta_broker_cash_usd"] = -499.99; save_bad(b);
          CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-v3s", "t", engine::review_revision(*e.ctx->db().get_order_by_id("ord-v3s"))), engine::EngineError); }
        // (d) Arbitrary pre_kv key ("kill_switch") MUST reject!
        { auto b = good; b["pre_kv"]["kill_switch"] = "false"; save_bad(b);
          CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-v3s", "t", engine::review_revision(*e.ctx->db().get_order_by_id("ord-v3s"))), engine::EngineError); }

        // Restore untouched valid snapshot -> reverses cleanly!
        save_bad(good);
        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-v3s", "valid", engine::review_revision(*e.ctx->db().get_order_by_id("ord-v3s"))).value("ok", false));
    }
}

}  // TEST_SUITE
