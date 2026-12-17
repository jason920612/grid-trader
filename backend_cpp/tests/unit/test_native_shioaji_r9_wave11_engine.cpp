// Wave R11 Financial Engine, ClassicGrid Basis/Edit/Replay, Reversal, Cross-Day Adoption & T+1 suite (Round 9 + AG R9):
//   R9-02 E2E (unpriced lead deal [1@null, 0.5@120, 0.5@120] never steals $120 onto share 1; later priced deals finalize)
//   R9-03 (P1: mixed legacy+new ClassicGrid initial-buy replay reconstructs uniquely & conserves total_cost_basis on 0-sum;
//     ambiguous 2-untracked-rows x 2-levels mixed correction aborts BEFORE DB write leaving tentative/pending intact)
//   R9-04 + AG-R9-P1-1 + AG-R9-P1-2 + AG-R9-P2-1 + AG-R9-P3-1 (edit_classic_grid_bot rebuilds exact cg_lv_basis & blocks
//     pending price finalization; transfer_bot_shares_to_manual & delete_bot clear cg_lv_basis; add_to_level zero guard)
//   R9-05 + R9-18 + R9-21 (reversal blocks when sibling corrected cg_lv_basis; v3+ snapshot aborts if in-place fill match
//     fails instead of delete+reinsert; KV restoration preserves exact original updated_at timestamp)
//   R9-07 (P1: cross-day recycled broker_order_id auto-binds via reconcile_unknown_orders & AdoptBrokerOrder + immediate kill cancel)
//   R9-09 (P2: TW T+1 confirmed-zero preserved on missing yd_quantity; disappeared symbol evicts stale positive cap)
//   R9-10 (P2: ClassicGrid descending exact slice replay [200.00 -> 200.01] yields lv1=100.00, lv0=100.01 bit-for-bit)
//   R9-12 + AG-R9-P2-2 + AG-R9-P3-1 (full unpriced cancel stays NeedsReview & auto-recovers clearing identity_conflict;
//     exact chunk 1 + exact_cum_gross empty-deals chunk 2 clears deals_gross_pending)
#include "m4b_support.hpp"

#include "broker/shioaji_common.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/t1_lock.hpp"
#include "engine/tentative_price.hpp"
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
using m4a::tpe;

namespace {

storage::OrderRecord mk_ord(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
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
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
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

void seed_cash(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

void zero_us_fees(m4a::Env& e) {
    e.settings.fee_rate_pct = Ratio{};
    e.settings.overflow_fee_rate_pct = Ratio{};
    e.settings.overflow_min_fee_usd = Money{};
    e.settings.taf_fee_per_share_usd = Ratio{};
    e.settings.taf_max_fee_usd = Money{};
    e.settings.sec_fee_rate_per_million = Ratio{};
}

BrokerTradeStatus mk_fill(const std::string& bid, const std::string& sym, Action a, std::int64_t oq, std::int64_t fq,
                          const char* avg_px, TradeStatus st = TradeStatus::Filled, bool tentative = false) {
    BrokerTradeStatus u;
    u.broker_order_id = bid;
    u.symbol = sym;
    u.action = a;
    u.order_datetime_ms = ny("2026-12-15", 10, 0);
    u.has_action = true;
    u.order_qty = Shares::of(oq);
    u.filled_qty = Shares::of(fq);
    u.status = st;
    if (avg_px != nullptr) u.avg_fill_price = px(avg_px);
    if (avg_px && !tentative) u.exact_avg_fill_price = m4a::ratio(avg_px);
    u.price_is_tentative = tentative;
    return u;
}

storage::BotConfig mk_cg_bot(m4a::Env& e, const std::string& id, const std::string& sym, int n_levels,
                             std::int64_t per_grid_sh, double base_px, double step_px, const char* budget = "250000.00") {
    storage::BotConfig b;
    b.id = id;
    b.name = "CG-" + id;
    b.symbol = sym;
    b.strategy_type = storage::StrategyType::ClassicGrid;
    b.status = core::BotStatus::Monitoring;
    b.cycle_count = 1;
    b.budget_usd = money(budget);
    storage::ClassicGridConfig cg;
    cg.lower_price = Px::from_raw(static_cast<std::int64_t>(base_px * 10000));
    cg.upper_price = Px::from_raw(static_cast<std::int64_t>((base_px + n_levels * step_px) * 10000));
    cg.grid_count = n_levels;
    cg.per_grid_shares = Shares::of(per_grid_sh);
    cg.initial_buy_enabled = true;
    cg.initial_buy_done = true;
    for (int i = 0; i <= n_levels; ++i) {
        cg.grid_prices.push_back(Px::from_raw(static_cast<std::int64_t>((base_px + i * step_px) * 10000)));
    }
    for (int i = 0; i < n_levels; ++i) {
        storage::ClassicGridLevel lv;
        lv.index = i;
        lv.buy_price = cg.grid_prices[static_cast<std::size_t>(i)];
        lv.sell_price = cg.grid_prices[static_cast<std::size_t>(i + 1)];
        cg.levels.push_back(lv);
    }
    b.classic_grid = std::move(cg);
    e.ledger->save_bot(b, e.ctx->now_iso());
    return b;
}

BrokerDeal mk_deal(std::int64_t whole_q, const char* exact_q, const char* px_s, std::int64_t ts_ms, const char* seq) {
    BrokerDeal d;
    d.qty = Shares::of(whole_q);
    d.price = px(px_s);
    d.exact_price = ratio(px_s);
    d.seq = seq;
    d.ts_utc_ms = ts_ms;
    d.exact_qty = ratio(exact_q);
    return d;
}

}  // namespace

TEST_SUITE("native.shioaji.r9.wave11.engine") {

TEST_CASE("W11-E1: R9-02 E2E missing-price lead deal, R9-12/AG-R9-P3-1 full unpriced cancel, AG-R9-P2-2 exact chunk 1") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "100000.00");
    zero_us_fees(e);

    // 1. R9-02 E2E: buy 1@100 tentative -> sell 1@130 -> broker sends 2@110 with [1@null, 0.5@120, 0.5@120].
    //    parse_trade_deals_and_status clears deals[] so share 1 is NOT hijacked to $120; final priced deals settle exact $100/$120!
    {
        (void)mk_ord(e, "ord-r902-b", "B902", "AAPL", Action::Buy, 2, "120.00");
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B902", "AAPL", Action::Buy, 2, 1, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        (void)mk_ord(e, "ord-r902-s", "S902", "AAPL", Action::Sell, 1, "130.00");
        auto us = mk_fill("S902", "AAPL", Action::Sell, 1, 1, "130.00", TradeStatus::Filled, false);
        us.deals_qty = Shares::of(1);
        us.exact_cum_gross = money("130.00");
        (void)engine::process_single_order_update(*e.ctx, us);

        BrokerTradeStatus partial_unpriced;
        partial_unpriced.broker_order_id = "B902";
        partial_unpriced.symbol = "AAPL";
        partial_unpriced.action = Action::Buy;
        partial_unpriced.order_datetime_ms = e.clock.now_utc_ms();
        partial_unpriced.has_action = true;
        partial_unpriced.order_qty = Shares::of(2);
        FeedJson w = {{"deal_quantity", 2}};
        FeedJson st = {{"status", "Filled"}, {"deal_quantity", 2}, {"avg_price", "110.00"},
                       {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", "1"}, {"price", nullptr}, {"ts", 1000}},
                                                  {{"seq", "2"}, {"quantity", "0.5"}, {"price", "120.00"}, {"ts", 1001}},
                                                  {{"seq", "3"}, {"quantity", "0.5"}, {"price", "120.00"}, {"ts", 1002}}})}};
        parse_trade_deals_and_status(w, st, px("110.00"), 1, true, "Filled", partial_unpriced);
        CHECK(partial_unpriced.deals.empty());
        (void)engine::process_single_order_update(*e.ctx, partial_unpriced);
        CHECK(e.ledger->get_kv("deals_gross_pending:ord-r902-b").has_value());
        // Share 1 was NOT mispriced to $120 (realized PnL stayed > $15, NOT $9.98)!
        CHECK(e.ledger->total_manual_realized_pnl() > money("15.00"));

        // Complete deals fix share 1 at $100 and share 2 at $120, leaving $29.99 realized and $120.00 average cost.
        auto full_priced = mk_fill("B902", "AAPL", Action::Buy, 2, 2, "110.00", TradeStatus::Filled, false);
        full_priced.deals_qty = Shares::of(2);
        full_priced.priced_filled_qty = ratio("2");
        full_priced.exact_cum_gross = money("220.00");
        full_priced.deals = {
            mk_deal(1, "1", "100.00", 1000, "1"),
            mk_deal(0, "0.5", "120.00", 1001, "2"),
            mk_deal(0, "0.5", "120.00", 1002, "3"),
        };
        (void)engine::process_single_order_update(*e.ctx, full_priced);
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:ord-r902-b").has_value());
        CHECK(e.ledger->get_manual_position("AAPL")->avg_cost == px("120.00"));
        // Share 1 bought @ $100 (fee slice $0.00 of $0.01 min across 2 sh), sold @ $130 ($0.01 sell fee) -> $29.99!
        CHECK(e.ledger->total_manual_realized_pnl() == money("29.99"));
    }

    // 2. R9-12 + AG-R9-P3-1: full-qty unpriced cancel stays NeedsReview + unverified_cancel; clean Filled clears both KVs!
    {
        (void)mk_ord(e, "ord-r912", "B912", "MSFT", Action::Buy, 10, "100.00");
        BrokerTradeStatus uc;
        uc.broker_order_id = "B912";
        uc.symbol = "MSFT";
        uc.action = Action::Buy;
        uc.order_datetime_ms = e.clock.now_utc_ms();
        uc.has_action = true;
        uc.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 10}};
        FeedJson st = {{"status", "Cancelled"}, {"deal_quantity", 10}, {"deals", FeedJson::array()}};
        parse_trade_deals_and_status(w, st, px("100.00"), 1, true, "Cancelled", uc);
        CHECK(uc.unverified_cancel);
        CHECK(uc.price_is_tentative);
        (void)engine::process_single_order_update(*e.ctx, uc);
        auto after1 = *e.ledger->get_order_by_id("ord-r912");
        CHECK(after1.status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("unverified_cancel:ord-r912").has_value());

        // Seed identity_conflict too (AG-R9-P3-1), then send confirmed Filled with real price -> auto-recovers & clears both!
        e.ledger->set_kv("identity_conflict:ord-r912", "stale", e.ctx->now_iso());
        auto ok_f = mk_fill("B912", "MSFT", Action::Buy, 10, 10, "99.50", TradeStatus::Filled, false);
        ok_f.order_datetime_ms = e.clock.now_utc_ms();
        ok_f.deals_qty = Shares::of(10);
        ok_f.exact_cum_gross = money("995.00");
        (void)engine::process_single_order_update(*e.ctx, ok_f);
        auto after2 = *e.ledger->get_order_by_id("ord-r912");
        CHECK(after2.status == OrderStatus::Filled);
        CHECK_FALSE(after2.tentative_fill_price);
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:ord-r912").has_value());
        CHECK_FALSE(e.ledger->get_kv("identity_conflict:ord-r912").has_value());
    }

    // 3. AG-R9-P2-2: exact chunk 1 + exact_cum_gross empty-deals chunk 2 clears deals_gross_pending cleanly!
    {
        (void)mk_ord(e, "ord-p22", "BP22", "AMD", Action::Buy, 10, "102.00");
        auto c1 = mk_fill("BP22", "AMD", Action::Buy, 10, 5, "100.00", TradeStatus::PartiallyFilled, false);
        c1.deals_qty = Shares::of(5);
        c1.exact_cum_gross = money("500.00");
        (void)engine::process_single_order_update(*e.ctx, c1);
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:ord-p22").has_value());

        auto c2 = mk_fill("BP22", "AMD", Action::Buy, 10, 10, "101.00", TradeStatus::Filled, false);
        c2.deals_qty = Shares::of(10);
        c2.exact_cum_gross = money("1010.00");  // deals[] intentionally empty (same-ts unseq deals cleared)
        (void)engine::process_single_order_update(*e.ctx, c2);
        CHECK(e.ledger->get_order_by_id("ord-p22").value().status == OrderStatus::Filled);
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:ord-p22").has_value());
    }
}

TEST_CASE("W11-E2: R9-03 mixed legacy+new ClassicGrid conservation & fail-closed abort; R9-10 descending exact slice") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "200000.00");
    zero_us_fees(e);

    // 1. R9-03 Part A: Fill 1 legacy (untracked in cg_init_fills -> lv1), Fill 2 new (tracked {0: 100}).
    //    Zero-sum correction (+10 on Fill 1, -10 on Fill 2, net $0) MUST conserve total_cost_basis!
    {
        (void)mk_cg_bot(e, "bot-r903a", "NVDA", 2, 100, 90.0, 10.0);
        (void)mk_ord(e, "ord-3a", "B3A", "NVDA", Action::Buy, 200, "100.10", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r903a"), -1, 1);
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B3A", "NVDA", Action::Buy, 200, 100, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        // Simulate pre-upgrade legacy state: delete cg_init_fills after Fill 1 (keeping cg_init_alloc!)
        e.ledger->delete_kv("cg_init_fills:ord-3a");
        // Fill 2 arrives post-upgrade -> writes ONLY cum=200 -> {0: 100} into cg_init_fills!
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B3A", "NVDA", Action::Buy, 200, 200, "100.00",
                                                                  TradeStatus::Filled, true));
        const Money before_basis = e.ledger->get_bot("bot-r903a")->total_cost_basis;
        CHECK(before_basis == money("20000.01"));

        auto corr = mk_fill("B3A", "NVDA", Action::Buy, 200, 200, "100.00", TradeStatus::Filled, false);
        corr.deals_qty = Shares::of(200);
        corr.exact_cum_gross = money("20000.00");
        corr.deals = {mk_deal(100, "100", "100.10", 1000, "1"), mk_deal(100, "100", "99.90", 1001, "2")};
        (void)engine::process_single_order_update(*e.ctx, corr);
        const auto bot = *e.ledger->get_bot("bot-r903a");
        CHECK(bot.total_cost_basis == before_basis);  // EXACT 100% conservation!
        const auto basis_map = engine::load_cg_lv_basis(*e.ctx, "bot-r903a");
        CHECK(basis_map.at(1) == money("10010.00"));
        CHECK(basis_map.at(0) == money("9990.00"));
    }

    // 2. R9-03 Part B: 2 untracked legacy fills across 2 levels + 1 tracked new fill -> CANNOT uniquely reconstruct ->
    //    apply_tentative_price_correction aborts BEFORE DB write leaving tentative_fill_price & basis untouched!
    {
        (void)mk_cg_bot(e, "bot-r903b", "TSLA", 2, 100, 90.0, 10.0);
        (void)mk_ord(e, "ord-3b", "B3B", "TSLA", Action::Buy, 150, "100.10", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r903b"), -1, 1);
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B3B", "TSLA", Action::Buy, 150, 60, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B3B", "TSLA", Action::Buy, 150, 110, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        // Wipe cg_init_fills for first 2 legacy fills (60 + 50 spanning lv1 & lv0!)
        e.ledger->delete_kv("cg_init_fills:ord-3b");
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B3B", "TSLA", Action::Buy, 150, 150, "100.00",
                                                                  TradeStatus::Filled, true));
        const Money before_b = e.ledger->get_bot("bot-r903b")->total_cost_basis;
        auto corr = mk_fill("B3B", "TSLA", Action::Buy, 150, 150, "100.00", TradeStatus::Filled, false);
        corr.deals_qty = Shares::of(150);
        corr.exact_cum_gross = money("15000.00");
        corr.deals = {mk_deal(60, "60", "100.10", 1000, "1"), mk_deal(50, "50", "99.88", 1001, "2"),
                      mk_deal(40, "40", "100.00", 1002, "3")};
        (void)engine::process_single_order_update(*e.ctx, corr);
        CHECK(e.ledger->get_order_by_id("ord-3b")->tentative_fill_price);  // stayed pending!
        CHECK(e.ledger->get_bot("bot-r903b")->total_cost_basis == before_b);
    }

    // 3. R9-10: 2-level initial buy (1 sh lv1 + 1 sh lv0) at $200.00 corrected to $200.01 -> lv1=$100.00, lv0=$100.01!
    {
        (void)mk_cg_bot(e, "bot-r910", "META", 2, 1, 90.0, 10.0);
        (void)mk_ord(e, "ord-10", "B10", "META", Action::Buy, 2, "100.01", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r910"), -1, 1);
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B10", "META", Action::Buy, 2, 2, "100.00",
                                                                  TradeStatus::Filled, true));
        auto corr = mk_fill("B10", "META", Action::Buy, 2, 2, "100.0050", TradeStatus::Filled, false);
        corr.deals_qty = Shares::of(2);
        corr.exact_cum_gross = money("200.01");
        corr.deals = {mk_deal(2, "2", "100.0050", 1000, "1")};
        (void)engine::process_single_order_update(*e.ctx, corr);
        const auto basis_map = engine::load_cg_lv_basis(*e.ctx, "bot-r910");
        CHECK(basis_map.at(1) == money("100.00"));
        CHECK(basis_map.at(0) == money("100.01"));
    }
}

TEST_CASE("W11-E3: R9-04/AG-R9-P1-1 edit rebuilds cg_lv_basis, AG-R9-P2-1 pending block, AG-R9-P1-2 transfer & zero guard, AG-R9-P3-1 delete") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "200000.00");
    zero_us_fees(e);
    e.mock->quotes["INTC"] = px("10.50");

    // 1. R9-04 + AG-R9-P1-1 + AG-R9-P2-1: 1,000 sh on lv0 ($10,005.00 basis + $0.01 fee).
    {
        (void)mk_cg_bot(e, "bot-ed", "INTC", 2, 1000, 9.0, 2.0, "30000.00");
        (void)mk_ord(e, "ord-ed-b", "BED", "INTC", Action::Buy, 1000, "10.01", OrderStatus::Submitted,
                     storage::LegType::Tranche, std::string("bot-ed"), 0, 1);
        // First tentative fill -> AG-R9-P2-1: preview can_apply=false & edit throws BEFORE cancelling open orders!
        (void)engine::process_single_order_update(*e.ctx, mk_fill("BED", "INTC", Action::Buy, 1000, 500, "10.00",
                                                                  TradeStatus::PartiallyFilled, true));
        engine::ClassicGridEditParams ep;
        ep.lower_price = px("8.00");
        ep.upper_price = px("14.00");
        ep.grid_count = 4;
        ep.budget_usd = money("25000.00");
        ep.idempotency_key = "ed-pending-1";
        const auto pv_block = engine::preview_edit_classic_grid_bot(*e.ctx, "bot-ed", ep);
        CHECK_FALSE(pv_block["can_apply"].get<bool>());
        CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, "bot-ed", ep), engine::EngineError);
        CHECK(e.mock->cancel_calls == 0);

        // Finalize fill at exact $10,005.00 (500@10.00 + 500@10.01) -> cg_lv_basis={"0":"10005.00"}, total_cost_basis=$10,005.01!
        auto ub2 = mk_fill("BED", "INTC", Action::Buy, 1000, 1000, "10.0050", TradeStatus::Filled, false);
        ub2.deals_qty = Shares::of(1000);
        ub2.exact_cum_gross = money("10005.00");
        ub2.deals = {mk_deal(500, "500", "10.00", 1000, "1"), mk_deal(500, "500", "10.01", 1001, "2")};
        (void)engine::process_single_order_update(*e.ctx, ub2);
        CHECK(e.ledger->get_bot("bot-ed")->total_cost_basis == money("10005.01"));

        // Structural edit remaps 1,000 sh onto new grid levels (per_grid_shares ~500 sh) and rebuilds cg_lv_basis!
        ep.budget_usd = money("20000.00");
        ep.idempotency_key = "ed-ok-key-0001";
        auto bot_p = *e.ledger->get_bot("bot-ed");
        bot_p.is_paused = true;
        e.ledger->save_bot(bot_p, e.ctx->now_iso());
        const auto res = engine::edit_classic_grid_bot(*e.ctx, *e.gw, "bot-ed", ep);
        REQUIRE(res["applied"] == true);
        const auto after_ed = *e.ledger->get_bot("bot-ed");
        const auto new_basis = engine::load_cg_lv_basis(*e.ctx, "bot-ed");
        Money sum_check;
        std::int64_t first_held_idx = -1;
        Shares first_held_sh;
        for (const auto& lv : after_ed.classic_grid->levels) {
            if (!lv.holding_shares.is_positive()) continue;
            if (first_held_idx < 0) { first_held_idx = lv.index; first_held_sh = lv.holding_shares; }
            sum_check = engine::r2(sum_check + new_basis.at(lv.index) + lv.entry_fee_usd);
        }
        CHECK(sum_check == money("10005.01"));  // 100% conserved!
        REQUIRE(first_held_idx >= 0);
        REQUIRE(first_held_sh < Shares::of(1000));

        // Sell just the first remapped level @ $11.00 -> realized PnL MUST be positive (NOT -$4,500+ from stale lv0=$10,005)!
        const Money expected_cost = engine::r2(new_basis.at(first_held_idx) +
                                               after_ed.classic_grid->levels[static_cast<std::size_t>(first_held_idx)].entry_fee_usd);
        (void)mk_ord(e, "ord-ed-s", "SED", "INTC", Action::Sell, first_held_sh.count(), "11.00", OrderStatus::Submitted,
                     storage::LegType::TpTier, std::string("bot-ed"), first_held_idx, 1);
        auto us = mk_fill("SED", "INTC", Action::Sell, first_held_sh.count(), first_held_sh.count(), "11.00",
                          TradeStatus::Filled, false);
        us.deals_qty = first_held_sh;
        us.exact_cum_gross = engine::notional_2dp(px("11.00"), first_held_sh);
        (void)engine::process_single_order_update(*e.ctx, us);
        const auto after_sell = *e.ledger->get_bot("bot-ed");
        CHECK(after_sell.realized_profit_usd == engine::r2(*us.exact_cum_gross - money("0.01") - expected_cost));
        CHECK(after_sell.total_cost_basis == engine::r2(money("10005.01") - expected_cost));
    }

    // 2. AG-R9-P1-2 + AG-R9-P3-1: transfer_bot_shares_to_manual & delete_bot clear cg_lv_basis; add_to_level zero guard!
    {
        (void)mk_cg_bot(e, "bot-tr", "IBM", 2, 1000, 9.0, 2.0, "30000.00");
        (void)mk_ord(e, "ord-tr-b1", "BTR1", "IBM", Action::Buy, 1000, "10.01", OrderStatus::Submitted,
                     storage::LegType::Tranche, std::string("bot-tr"), 0, 1);
        auto u1 = mk_fill("BTR1", "IBM", Action::Buy, 1000, 1000, "10.0050", TradeStatus::Filled, false);
        u1.deals_qty = Shares::of(1000); u1.exact_cum_gross = money("10005.00");
        (void)engine::process_single_order_update(*e.ctx, u1);
        CHECK(e.ledger->get_kv("cg_lv_basis:bot-tr").has_value());

        (void)engine::transfer_bot_shares_to_manual(*e.ctx, "bot-tr");
        CHECK_FALSE(e.ledger->get_kv("cg_lv_basis:bot-tr").has_value());

        // Defense-in-depth: even if stale cg_lv_basis KV were present while holding_shares==0, add_to_level ignores it!
        engine::save_cg_lv_basis(*e.ctx, "bot-tr", {{0, money("10005.00")}});
        (void)mk_ord(e, "ord-tr-b2", "BTR2", "IBM", Action::Buy, 1000, "10.00", OrderStatus::Submitted,
                     storage::LegType::Tranche, std::string("bot-tr"), 0, 1);
        auto u2 = mk_fill("BTR2", "IBM", Action::Buy, 1000, 1000, "10.00", TradeStatus::Filled, false);
        u2.deals_qty = Shares::of(1000); u2.exact_cum_gross = money("10000.00");
        (void)engine::process_single_order_update(*e.ctx, u2);
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-tr").at(0) == money("10000.00"));
        CHECK(e.ledger->get_bot("bot-tr")->classic_grid->levels[0].entry_price == px("10.00"));

        CHECK(engine::delete_bot(*e.ctx, "bot-tr", true));
        CHECK_FALSE(e.ledger->get_kv("cg_lv_basis:bot-tr").has_value());
    }
}

TEST_CASE("W11-E4: R9-05 reversal blocks after sibling cg_lv_basis change, R9-18 strict in-place restore, R9-21 KV updated_at") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "500000.00");
    zero_us_fees(e);

    // 1. R9-05: earlier sibling corrects lv2 (+4) and lv1 (-4) after a manual fill on lv0.
    {
        (void)mk_cg_bot(e, "bot-r905", "GOOG", 3, 1000, 90.0, 10.0, "400000.00");
        // Earlier initial buy filling lv2 & lv1 (1,000 sh each @ $100.00 tentative).
        (void)mk_ord(e, "ord-5-early", "B5E", "GOOG", Action::Buy, 2000, "100.01", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r905"), -1, 1);
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B5E", "GOOG", Action::Buy, 2000, 1000, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B5E", "GOOG", Action::Buy, 2000, 2000, "100.00",
                                                                  TradeStatus::Filled, true));

        // Operator manually fills lv0 (1,000 sh @ $100.00; B5E filled lv2 & lv1 in descending pass_desc order!).
        (void)mk_ord(e, "ord-5-man", "B5M", "GOOG", Action::Buy, 1000, "100.00", OrderStatus::NeedsReview,
                     storage::LegType::Tranche, std::string("bot-r905"), 0, 1);
        engine::ReviewRequest req;
        req.order_id = "ord-5-man";
        req.action = engine::ReviewAction::MarkFilled;
        req.filled_quantity = Shares::of(1000);
        req.fill_price = px("100.00");
        req.fee = money("0.01");
        (void)engine::resolve_review_order(*e.ctx, req);

        // Now earlier sibling B5E receives confirmed deals shifting lv2 +$4 and lv1 -$4 (display still $100.00!).
        auto corr = mk_fill("B5E", "GOOG", Action::Buy, 2000, 2000, "100.00", TradeStatus::Filled, false);
        corr.deals_qty = Shares::of(2000);
        corr.exact_cum_gross = money("200000.00");
        corr.deals = {mk_deal(1000, "1000", "100.0040", 1000, "1"), mk_deal(1000, "1000", "99.9960", 1001, "2")};
        (void)engine::process_single_order_update(*e.ctx, corr);
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-r905").at(2) == money("100004.00"));
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-r905").at(1) == money("99996.00"));

        // Reversing ord-5-man MUST be rejected so sibling B5E's +$4/-$4 correction is NEVER overwritten!
        CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-5-man", "test", engine::review_revision(*e.ctx->db().get_order_by_id("ord-5-man"))), engine::EngineError);
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-r905").at(2) == money("100004.00"));
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-r905").at(1) == money("99996.00"));
    }

    // 2. R9-18 + R9-21: reversal restores exact pre_kv updated_at timestamp; missing pre-fill row aborts v3+ reversal!
    {
        (void)mk_ord(e, "ord-r921", "B921", "ORCL", Action::Buy, 10, "100.00");
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B921", "ORCL", Action::Buy, 10, 5, "100.00",
                                                                  TradeStatus::PartiallyFilled, true));
        e.ledger->set_kv("deals_gross_pending:ord-r921", "2026-12-14T09:00:00Z", "2026-12-14T09:00:00Z");
        auto o = *e.ledger->get_order_by_id("ord-r921");
        o.status = OrderStatus::NeedsReview;
        e.ledger->save_order(o);

        e.clock.advance_ms(3'600'000);
        engine::ReviewRequest req;
        req.order_id = "ord-r921";
        req.action = engine::ReviewAction::MarkFilled;
        req.filled_quantity = Shares::of(10);
        req.fill_price = px("99.50");
        req.fee = money("0.01");
        (void)engine::resolve_review_order(*e.ctx, req);

        e.clock.advance_ms(3'600'000);
        (void)engine::reverse_manual_fill(*e.ctx, "ord-r921", "restore check", engine::review_revision(*e.ctx->db().get_order_by_id("ord-r921")));
        const auto kv = e.ledger->get_kv_with_updated_at("deals_gross_pending:ord-r921");
        REQUIRE(kv.has_value());
        CHECK(kv->first == "2026-12-14T09:00:00Z");
        CHECK(kv->second == "2026-12-14T09:00:00Z");  // R9-21 exact updated_at preserved!

        // R9-18: re-do MarkFilled, then tamper pre-fill row out of order_fills -> v3+ reversal MUST throw (never reinsert)!
        req.idempotency_key = "review-r921-fresh";
        req.expected_revision = engine::review_revision(*e.ledger->get_order_by_id(req.order_id));
        (void)engine::resolve_review_order(*e.ctx, req);
        e.ledger->delete_order_fills_above("ord-r921", Shares::of(0));
        CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "ord-r921", "tampered", engine::review_revision(*e.ctx->db().get_order_by_id("ord-r921"))), engine::EngineError);
    }
}

TEST_CASE("W11-E5: R9-07 cross-day recycled ID binding + immediate kill cancel; R9-09 TW T+1 confirmed-zero & eviction") {
    // 1. R9-07 Part A & B: yesterday's terminal order owns "REC-1" / "REC-2"; today's unlinked order binds & kill-cancels!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "100000.00");
        (void)mk_ord(e, "ord-old-1", "REC-1", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Filled,
                     storage::LegType::Spot, std::nullopt, -1, 1, std::string("2026-12-14"));
        (void)mk_ord(e, "ord-new-1", "", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Unknown);
        e.ctx->kill().engage();  // Kill Switch engaged!

        BrokerTradeStatus live1;
        live1.broker_order_id = "REC-1";
        live1.symbol = "NVDA";
        live1.action = Action::Buy;
        live1.has_action = true;
        live1.order_qty = Shares::of(10);
        live1.limit_price = px("100.00");
        live1.status = TradeStatus::Submitted;
        live1.order_datetime_ms = ny("2026-12-15", 11, 0);
        e.mock->all_trades = {live1};
        e.mock->statuses["REC-1"] = live1;

        (void)engine::reconcile_unknown_orders(*e.ctx);
        const auto bound1 = *e.ledger->get_order_by_id("ord-new-1");
        CHECK(bound1.broker_order_id == "REC-1");
        CHECK(e.mock->cancel_calls >= 1);

        // Part B: manual AdoptBrokerOrder on cross-day recycled "REC-2" while Kill Switch active -> binds & cancels!
        const std::int64_t cancels_before = e.mock->cancel_calls;
        (void)mk_ord(e, "ord-old-2", "REC-2", "AAPL", Action::Buy, 5, "200.00", OrderStatus::Cancelled,
                     storage::LegType::Spot, std::nullopt, -1, 1, std::string("2026-12-14"));
        (void)mk_ord(e, "ord-new-2", "", "AAPL", Action::Buy, 5, "200.00", OrderStatus::NeedsReview);
        BrokerTradeStatus live2 = live1;
        live2.broker_order_id = "REC-2";
        live2.symbol = "AAPL";
        live2.order_qty = Shares::of(5);
        live2.limit_price = px("200.00");
        e.mock->statuses["REC-2"] = live2;

        engine::ReviewRequest adopt;
        adopt.order_id = "ord-new-2";
        adopt.action = engine::ReviewAction::AdoptBrokerOrder;
        adopt.broker_order_id = "REC-2";
        (void)engine::resolve_review_order(*e.ctx, adopt);
        CHECK(e.ledger->get_order_by_id("ord-new-2")->broker_order_id == "REC-2");
        CHECK(e.mock->cancel_calls > cancels_before);

        // Negative control: same-day duplicate owner MUST still be rejected!
        (void)mk_ord(e, "ord-same-day", "", "AAPL", Action::Buy, 5, "200.00", OrderStatus::NeedsReview);
        adopt.order_id = "ord-same-day";
        CHECK_THROWS_AS((void)engine::resolve_review_order(*e.ctx, adopt), engine::EngineError);
    }

    // 2. R9-09: TW T+1 confirmed-zero preserved when intraday buy lacks yd_quantity; disappeared row evicts positive cap!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        BrokerPosition p2330;
        p2330.symbol = "2330"; p2330.quantity = Shares::of(1000); p2330.yd_quantity = Shares::of(1000);
        e.mock->positions = {p2330};
        const auto c1 = engine::broker_sell_cap_status(*e.ctx, "2317", true);
        CHECK(c1.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(c1.cap == Shares::of(0));  // confirmed absent => 0

        // Refresh #2: 2317 bought intraday appears with yd_quantity = nullopt -> MUST remain Confirmed(0), NOT Unavailable!
        BrokerPosition p2317_missing;
        p2317_missing.symbol = "2317"; p2317_missing.quantity = Shares::of(500); p2317_missing.yd_quantity = std::nullopt;
        e.mock->positions = {p2330, p2317_missing};
        const auto c2 = engine::broker_sell_cap_status(*e.ctx, "2317", true);
        CHECK(c2.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(c2.cap == Shares::of(0));

        // Refresh #3: 2330 completely sold/disappeared from healthy full snapshot -> MUST evict stale 1,000 cap -> Confirmed(0)!
        BrokerPosition p2317_zero;
        p2317_zero.symbol = "2317"; p2317_zero.quantity = Shares::of(500); p2317_zero.yd_quantity = Shares::of(0);
        e.mock->positions = {p2317_zero};
        const auto c3 = engine::broker_sell_cap_status(*e.ctx, "2330", true);
        CHECK(c3.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(c3.cap == Shares::of(0));
    }
}

}  // TEST_SUITE
