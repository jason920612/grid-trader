// Wave R10 Financial Engine, ClassicGrid Basis, Reversal, T+1, Review Resolution & ETF CRUD suite (Round 8 + AG R8):
//   R8-01 (P0 engine defense-in-depth: upd.filled_qty > order.quantity quarantined without clamping/booking)
//   R8-02 (fractional US deals [0.5@100, 0.5@100, 1@102] slice chunk 1=$100 & chunk 2=$102; empty-deals retains pending)
//   R8-03 + R8-05 (ClassicGrid 2-level zero-sum initial buy replay -10/+10; 500@10.00+500@10.01=$10,005 HalfEven basis
//     conserved on full sell; $0.04 fee across 6 identical levels sums to exact $0.04, never $0.05)
//   R8-04 + R8-22 + R8-23 (ClassicGrid reversal restores cg_init_alloc/cg_init_fills/cg_lv_basis, exact pre-fill
//     deals_gross_pending timestamp, in-place order_fills with broker_order_id; loss-making sell reversal nets 0.00
//     across ALL 7 cashflow columns including principal_returned_usd & profit_compounded_usd)
//   AG-R8-P1-4 + AG-R8-P3-3 + R8-30 + R8-24 (undated cross-day recycled ID quarantine wording + MarkFilled succeeds
//     without Catch-22; identity_conflict cleared on MarkCancelled/100%-MarkFilled; CustomEtf sell calls get_quote 0x)
//   R8-06 + R8-07 + R8-20 + R8-27/AG-R8-P2-1 (TW partial missing yd_quantity preserves confirmed 1,000 cap; safe_cancel
//     forwards CancelTargetHint; reconcile_unknown_orders propagates errors; delete_custom_etf checks held before cancel)
#include "m4b_support.hpp"

#include "engine/classic_grid_exec.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/t1_lock.hpp"
#include "engine/tentative_price.hpp"
#include "engine/unknown_orders.hpp"

#include <atomic>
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
                            std::int64_t leg_idx = -1, std::int64_t cyc = 1) {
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
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.effective_et_date = e.ctx->session().et_date_str;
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
                             std::int64_t per_grid_sh, double base_px, double step_px) {
    storage::BotConfig b;
    b.id = id;
    b.name = "CG-" + id;
    b.symbol = sym;
    b.strategy_type = storage::StrategyType::ClassicGrid;
    b.status = core::BotStatus::Monitoring;
    b.cycle_count = 1;
    b.budget_usd = money("100000.00");
    storage::ClassicGridConfig cg;
    cg.lower_price = px("10.00");
    cg.upper_price = px("200.00");
    cg.grid_count = n_levels;
    cg.per_grid_shares = Shares::of(per_grid_sh);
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

TEST_SUITE("native.shioaji.r8.wave10.engine") {

TEST_CASE("W10-E1: R8-01 P0 engine over-qty quarantine + R8-02 fractional US deal chunk slicing & pending retention") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "50000.00");
    zero_us_fees(e);

    // 1. R8-01 (P0): engine refuses upd.filled_qty=12 > order.quantity=10 even if deal_conflict=false (NEVER clamps to 10!)
    (void)mk_ord(e, "ord-ovq", "OVQ-E", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted);
    const Money cash_before = e.ctx->pools().broker_cash_usd;
    (void)engine::process_single_order_update(*e.ctx, mk_fill("OVQ-E", "NVDA", Action::Buy, 10, 12, "100.00", TradeStatus::Filled));
    const auto ovq = e.ledger->get_order_by_id("ord-ovq");
    REQUIRE(ovq.has_value());
    CHECK(ovq->status == OrderStatus::NeedsReview);
    CHECK(ovq->filled_quantity == Shares::of(0));
    CHECK(e.ctx->pools().broker_cash_usd == cash_before);

    // 2. R8-02 part A: fractional US deals [0.5@100, 0.5@100, 1@102] slice chunk 1=$100 & chunk 2=$102 accurately;
    //    under R20-07/R21-P2-01, the $0.01 US flat minimum moves from smaller chunk #1 ($100) to larger chunk #2 ($102)!
    (void)mk_ord(e, "ord-fb", "FB-1", "AAPL", Action::Buy, 2, "102.00", OrderStatus::Submitted);
    (void)engine::process_single_order_update(
        *e.ctx, mk_fill("FB-1", "AAPL", Action::Buy, 2, 1, "100.00", TradeStatus::PartiallyFilled, true));
    // Sell 1st share @ $110 -> initially $100 + $0.01 fee -> $9.98 realized PnL
    (void)mk_ord(e, "ord-fs", "FS-1", "AAPL", Action::Sell, 1, "110.00", OrderStatus::Submitted);
    auto usell = mk_fill("FS-1", "AAPL", Action::Sell, 1, 1, "110.00", TradeStatus::Filled, false);
    usell.deals_qty = Shares::of(1); usell.exact_cum_gross = money("110.00");
    (void)engine::process_single_order_update(*e.ctx, usell);
    CHECK(e.ledger->total_manual_realized_pnl() == money("9.98"));  // $110 - $100 - $0.01 buy min fee - $0.01 sell min fee

    // 2nd fill arrives with fractional deals [0.5@100, 0.5@100, 1@102] = $202 total ($0.01 minimum moves to $102 chunk):
    auto u2 = mk_fill("FB-1", "AAPL", Action::Buy, 2, 2, "101.00", TradeStatus::Filled, false);
    u2.deals_qty = Shares::of(2);
    u2.exact_cum_gross = money("202.00");
    u2.deals = {
        mk_deal(0, "0.5", "100.00", 1000, "1"),
        mk_deal(0, "0.5", "100.00", 1001, "2"),
        mk_deal(1, "1", "102.00", 1002, "3"),
    };
    (void)engine::process_single_order_update(*e.ctx, u2);
    CHECK(e.ledger->total_manual_realized_pnl() == money("9.99"));  // chunk 1 stayed $100 (fee shifted to chunk 2)
    const auto pos = e.ledger->get_manual_position("AAPL");
    REQUIRE(pos.has_value());
    CHECK(pos->shares == Shares::of(1));
    CHECK(pos->total_cost_basis == money("102.01"));  // chunk 2 remaining basis = exact $102 + $0.01 min fee!
    CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:ord-fb").has_value());

    // 3. R8-02 part B: multi-chunk fill where deals[] is empty (unreliable order cleared) RETAINS deals_gross_pending!
    (void)mk_ord(e, "ord-unord", "UO-1", "MSFT", Action::Buy, 2, "102.00", OrderStatus::Submitted);
    (void)engine::process_single_order_update(
        *e.ctx, mk_fill("UO-1", "MSFT", Action::Buy, 2, 1, "100.00", TradeStatus::PartiallyFilled, true));
    auto uo2 = mk_fill("UO-1", "MSFT", Action::Buy, 2, 2, "101.00", TradeStatus::Filled, false);
    uo2.deals_qty = Shares::of(2);
    uo2.exact_cum_gross = money("202.00");
    // uo2.deals intentionally empty!
    (void)engine::process_single_order_update(*e.ctx, uo2);
    CHECK(e.ledger->get_kv("deals_gross_pending:ord-unord").has_value());
}

TEST_CASE("W10-E2: R8-03 ClassicGrid zero-sum multi-level initial buy replay + R8-05 HalfEven basis & exact fee slicing") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "200000.00");
    zero_us_fees(e);

    // 1. R8-03: 2-level ClassicGrid initial buy (200 sh): Fill 1 (100 sh -> lv1) & Fill 2 (100 sh -> lv0) at $99.90 tentative;
    //    lv0 sells 100 sh @ $105.00; deals arrive: Fill 1=$99.80 (-$10), Fill 2=$100.00 (+$10), net order diff=$0!
    {
        (void)mk_cg_bot(e, "bot-r803", "NVDA", 2, 100, 95.0, 5.0);
        (void)mk_ord(e, "ord-cg-i", "CGI-1", "NVDA", Action::Buy, 200, "100.00", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r803"), -1, 1);
        (void)engine::process_single_order_update(
            *e.ctx, mk_fill("CGI-1", "NVDA", Action::Buy, 200, 100, "99.90", TradeStatus::PartiallyFilled, true));
        (void)engine::process_single_order_update(
            *e.ctx, mk_fill("CGI-1", "NVDA", Action::Buy, 200, 200, "99.90", TradeStatus::Filled, true));
        // Sell lv0 (100 sh @ $105.00 -> tentative realized profit = $10500 - $9990 = $510.00):
        (void)mk_ord(e, "ord-cg-s0", "CGS-0", "NVDA", Action::Sell, 100, "105.00", OrderStatus::Submitted,
                     storage::LegType::TpTier, std::string("bot-r803"), 0, 1);
        auto us = mk_fill("CGS-0", "NVDA", Action::Sell, 100, 100, "105.00", TradeStatus::Filled, false);
        us.deals_qty = Shares::of(100); us.exact_cum_gross = money("10500.00");
        (void)engine::process_single_order_update(*e.ctx, us);
        const auto before = e.ledger->get_bot("bot-r803");
        REQUIRE(before.has_value());
        CHECK(before->realized_profit_usd == money("509.99"));

        // Confirmed deals arrive: Fill 1 (lv1) = $9,980 (-$10), Fill 2 (lv0) = $10,000 (+$10), net order diff = $0.00!
        auto uc = mk_fill("CGI-1", "NVDA", Action::Buy, 200, 200, "99.90", TradeStatus::Filled, false);
        uc.deals_qty = Shares::of(200);
        uc.exact_cum_gross = money("19980.00");
        uc.deals = {
            mk_deal(100, "100", "99.80", 1000, "1"),
            mk_deal(100, "100", "100.00", 1001, "2"),
        };
        (void)engine::process_single_order_update(*e.ctx, uc);
        const auto bot = e.ledger->get_bot("bot-r803");
        REQUIRE(bot.has_value());
        REQUIRE(bot->classic_grid.has_value());
        // Fill 1 (lv1) shifted -$10.01 (-$10 gross, -$0.01 fee re-sliced to Fill 2); Fill 2 (lv0) shifted +$10.01!
        CHECK(bot->realized_profit_usd == money("499.98"));
        CHECK(bot->classic_grid->realized_grid_profit_usd == money("499.98"));
        CHECK(bot->total_cost_basis == money("9980.00"));
        CHECK(bot->classic_grid->levels.at(1).entry_price == px("99.80"));
    }

    // 2. R8-05 part A: 500@10.00 + 500@10.01 = $10,005.00 (HalfEven avg = 10.00) -> full sell 1,000@11.00 = exact $995 gross gain!
    {
        (void)mk_cg_bot(e, "bot-r805a", "INTC", 2, 1000, 10.0, 1.0);
        (void)mk_ord(e, "ord-5a-b", "B5A", "INTC", Action::Buy, 1000, "10.01", OrderStatus::Submitted,
                     storage::LegType::Tranche, std::string("bot-r805a"), 0, 1);
        auto ub1 = mk_fill("B5A", "INTC", Action::Buy, 1000, 500, "10.00", TradeStatus::PartiallyFilled, false);
        ub1.deals_qty = Shares::of(500); ub1.exact_cum_gross = money("5000.00");
        (void)engine::process_single_order_update(*e.ctx, ub1);
        auto ub2 = mk_fill("B5A", "INTC", Action::Buy, 1000, 1000, "10.0050", TradeStatus::Filled, false);
        ub2.deals_qty = Shares::of(1000); ub2.exact_cum_gross = money("10005.00");
        ub2.deals = {
            mk_deal(500, "500", "10.00", 1000, "1"),
            mk_deal(500, "500", "10.01", 1001, "2"),
        };
        (void)engine::process_single_order_update(*e.ctx, ub2);
        const auto bought = e.ledger->get_bot("bot-r805a");
        REQUIRE(bought.has_value());
        REQUIRE(bought->classic_grid.has_value());
        CHECK(bought->classic_grid->levels.at(0).entry_price == px("10.00"));  // display HalfEven
        CHECK(bought->total_cost_basis == money("10005.01"));

        (void)mk_ord(e, "ord-5a-s", "S5A", "INTC", Action::Sell, 1000, "11.00", OrderStatus::Submitted,
                     storage::LegType::TpTier, std::string("bot-r805a"), 0, 1);
        auto us = mk_fill("S5A", "INTC", Action::Sell, 1000, 1000, "11.00", TradeStatus::Filled, false);
        us.deals_qty = Shares::of(1000); us.exact_cum_gross = money("11000.00");
        (void)engine::process_single_order_update(*e.ctx, us);
        const auto bot = e.ledger->get_bot("bot-r805a");
        REQUIRE(bot.has_value());
        CHECK(bot->realized_profit_usd == money("994.98"));  // EXACT $11,000 - $10,005 - $0.02 fees (NOT $999.98!)
        CHECK(bot->total_cost_basis == money("0.00"));
    }

    // 3. R8-05 part B: $0.04 fee split across 6 equal levels MUST sum to exact $0.04 (NOT $0.05!)
    {
        (void)mk_cg_bot(e, "bot-r805b", "AMD", 6, 100, 100.0, 2.0);
        (void)mk_ord(e, "ord-5b", "B5B", "AMD", Action::Buy, 600, "100.00", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r805b"), -1, 1);
        auto ub = mk_fill("B5B", "AMD", Action::Buy, 600, 600, "100.00", TradeStatus::Filled, false);
        ub.deals_qty = Shares::of(600); ub.exact_cum_gross = money("60000.00");
        (void)engine::process_single_order_update(*e.ctx, ub, money("0.04"));
        const auto bot = e.ledger->get_bot("bot-r805b");
        REQUIRE(bot.has_value());
        REQUIRE(bot->classic_grid.has_value());
        Money fee_sum;
        for (const auto& lv : bot->classic_grid->levels) fee_sum += lv.entry_fee_usd;
        CHECK(fee_sum == money("0.04"));
    }
}

TEST_CASE("W10-E3: R8-04 ClassicGrid alloc reversal, R8-22 in-place fills & exact pending ts, R8-23 loss sell 0.00 net ledger") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "200000.00");
    zero_us_fees(e);

    // 1. R8-04 + R8-22: ClassicGrid initial buy fills 100 sh -> lv1 with deals_gross_pending timestamp; manual MarkFilled
    //    adds 100 sh -> lv0; reverse_manual_fill restores cg_init_alloc/cg_init_fills/cg_lv_basis/pre_ts/in-place fills!
    {
        (void)mk_cg_bot(e, "bot-r804", "NVDA", 2, 100, 95.0, 5.0);
        (void)mk_ord(e, "ord-r804", "R804-1", "NVDA", Action::Buy, 200, "100.00", OrderStatus::Submitted,
                     storage::LegType::ManualBot, std::string("bot-r804"), -1, 1);
        (void)engine::process_single_order_update(
            *e.ctx, mk_fill("R804-1", "NVDA", Action::Buy, 200, 100, "100.00", TradeStatus::PartiallyFilled, true));
        e.ledger->set_kv("deals_gross_pending:ord-r804", "2026-12-14T10:00:00Z", e.ctx->now_iso());
        const auto pre_fills = e.ledger->list_order_fills("ord-r804");
        REQUIRE(pre_fills.size() == 1);
        auto ord = e.ledger->get_order_by_id("ord-r804");
        REQUIRE(ord.has_value());
        ord->status = OrderStatus::NeedsReview;
        e.ledger->save_order(*ord);
        e.clock.advance_ms(60'000);

        engine::ReviewRequest rq;
        rq.order_id = "ord-r804";
        rq.action = engine::ReviewAction::MarkFilled;
        rq.fill_price = px("100.00");
        rq.filled_quantity = Shares::of(200);
        rq.fee = money("0.00");
        rq.idempotency_key = "r804-mf-1";
        REQUIRE(engine::resolve_review_order(*e.ctx, rq).value("ok", false));
        CHECK(engine::load_cg_init_alloc(*e.ctx, "ord-r804").size() == 2);

        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-r804", "undo r804", engine::review_revision(*e.ctx->db().get_order_by_id("ord-r804"))).value("ok", false));
        // R8-04: cg_init_alloc & cg_init_fills restored to ONLY lv1: 100 (lv0 completely gone!)
        const auto alloc_after = engine::load_cg_init_alloc(*e.ctx, "ord-r804");
        CHECK(alloc_after.size() == 1);
        CHECK(alloc_after.at(1) == 100);
        // R8-22: exact original deals_gross_pending timestamp & original fill row id/broker_order_id preserved in-place!
        CHECK(e.ledger->get_kv("deals_gross_pending:ord-r804") == std::optional<std::string>("2026-12-14T10:00:00Z"));
        const auto post_fills = e.ledger->list_order_fills("ord-r804");
        REQUIRE(post_fills.size() == 1);
        CHECK(post_fills[0].id == pre_fills[0].id);
        CHECK(post_fills[0].broker_order_id == "R804-1");

        // Subsequent -$20 price correction on the remaining 100 sh MUST apply 100% to lv1 with $0 phantom realized PnL!
        auto uc = mk_fill("R804-1", "NVDA", Action::Buy, 200, 100, "99.80", TradeStatus::PartiallyFilled, false);
        uc.order_datetime_ms = ny("2026-12-15", 11, 0);
        uc.deals_qty = Shares::of(100); uc.exact_cum_gross = money("9980.00");
        uc.deals = {mk_deal(100, "100", "99.80", 1000, "1")};
        (void)engine::process_single_order_update(*e.ctx, uc);
        const auto bot = e.ledger->get_bot("bot-r804");
        REQUIRE(bot.has_value());
        CHECK(bot->realized_profit_usd == money("0.00"));
        CHECK(bot->total_cost_basis == money("9980.01"));
    }

    // 2. R8-23: loss-making ClassicGrid manual sell ($100 cost -> sold @ $90 -> realized=-$10, principal_returned=$90,
    //    compounded=$0) reversed -> ALL 7 cashflow ledger columns net to EXACT 0.00!
    {
        (void)mk_cg_bot(e, "bot-r823", "META", 2, 1, 95.0, 5.0);
        (void)mk_ord(e, "ord-23-b", "B23", "META", Action::Buy, 1, "100.00", OrderStatus::Submitted,
                     storage::LegType::Tranche, std::string("bot-r823"), 0, 1);
        auto ub = mk_fill("B23", "META", Action::Buy, 1, 1, "100.00", TradeStatus::Filled, false);
        ub.deals_qty = Shares::of(1); ub.exact_cum_gross = money("100.00");
        (void)engine::process_single_order_update(*e.ctx, ub);

        (void)mk_ord(e, "ord-23-s", "S23", "META", Action::Sell, 1, "90.00", OrderStatus::NeedsReview,
                     storage::LegType::TpTier, std::string("bot-r823"), 0, 1);
        e.clock.advance_ms(5'000);
        const std::int64_t pre_rowid = e.ledger->max_ledger_rowid();
        engine::ReviewRequest rq;
        rq.order_id = "ord-23-s";
        rq.action = engine::ReviewAction::MarkFilled;
        rq.fill_price = px("90.00");
        rq.filled_quantity = Shares::of(1);
        rq.fee = money("0.00");
        rq.idempotency_key = "r823-mf-1";
        REQUIRE(engine::resolve_review_order(*e.ctx, rq).value("ok", false));
        REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-23-s", "undo loss sell", engine::review_revision(*e.ctx->db().get_order_by_id("ord-23-s"))).value("ok", false));

        std::int64_t sh_sum = 0;
        Money g_sum, f_sum, r_sum, p_sum, sk_sum, cp_sum;
        for (const auto& cf : e.ledger->list_ledger_after_rowid(pre_rowid)) {
            sh_sum += cf.shares_sold.count();
            g_sum += cf.gross_proceeds_usd;
            f_sum += cf.fee_usd;
            r_sum += cf.realized_profit_usd;
            p_sum += cf.principal_returned_usd;
            sk_sum += cf.profit_skimmed_usd;
            cp_sum += cf.profit_compounded_usd;
        }
        CHECK(sh_sum == 0);
        CHECK(g_sum == money("0.00"));
        CHECK(f_sum == money("0.00"));
        CHECK(r_sum == money("0.00"));
        CHECK(p_sum == money("0.00"));
        CHECK(sk_sum == money("0.00"));
        CHECK(cp_sum == money("0.00"));
    }
}

TEST_CASE("W10-E4: AG-R8-P1-4 cross-day MarkFilled unblocked, AG-R8-P3-3 identity_conflict clear, R8-30 wording, R8-24 zero CustomEtf quote") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "50000.00");
    zero_us_fees(e);

    // 1. AG-R8-P1-4 + R8-30: yesterday's Filled order + today's Submitted order share recycled broker_order_id ->
    //    the undated report stays quarantined until today's fill is verified.
    auto old_o = mk_ord(e, "ord-yest", "REC-9", "AAPL", Action::Buy, 5, "100.00", OrderStatus::Filled);
    old_o.filled_quantity = Shares::of(5);
    old_o.submitted_et_date = "2026-12-14";
    old_o.effective_et_date = "2026-12-14";
    e.ledger->save_order(old_o);
    (void)mk_ord(e, "ord-today", "REC-9", "AAPL", Action::Buy, 5, "100.00", OrderStatus::Submitted);

    auto undated = mk_fill("REC-9", "AAPL", Action::Buy, 5, 5, "100.00", TradeStatus::Filled);
    undated.order_datetime_ms.reset();
    const auto qev = engine::process_single_order_update(*e.ctx, undated);
    REQUIRE(qev.has_value());
    CHECK(qev->payload.value("reason", std::string()).find("跨日") != std::string::npos);
    auto today = e.ledger->get_order_by_id("ord-today");
    REQUIRE(today.has_value());
    CHECK(today->status == OrderStatus::NeedsReview);

    engine::ReviewRequest mf;
    mf.order_id = "ord-today";
    mf.action = engine::ReviewAction::MarkFilled;
    mf.fill_price = px("100.00");
    mf.filled_quantity = Shares::of(5);
    mf.fee = money("0.00");
    mf.idempotency_key = "ag-p1-4-ok";
    // Undated evidence alone cannot authorize an offline override.
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, mf), engine::EngineError);
    auto tentative = mk_fill("REC-9", "AAPL", Action::Buy, 5, 5, "100.00", TradeStatus::Unknown, true);
    tentative.unverified_cancel = true;
    (void)engine::process_single_order_update(*e.ctx, tentative);
    today = e.ledger->get_order_by_id("ord-today");
    REQUIRE(today.has_value());
    REQUIRE(today->status == OrderStatus::NeedsReview);
    REQUIRE(today->filled_quantity == Shares::of(5));
    REQUIRE(today->tentative_fill_price);
    SUBCASE("dated terminal quantity with a provisional price permits MarkFilled") {
        e.mock->statuses["REC-9"] = mk_fill("REC-9", "AAPL", Action::Buy, 5, 5, "100.00", TradeStatus::Filled, true);
        REQUIRE(engine::resolve_review_order(*e.ctx, mf).value("ok", false));
        today = e.ledger->get_order_by_id("ord-today");
        REQUIRE(today.has_value());
        CHECK(today->manually_filled);
        CHECK(today->fill_price == px("100.00"));
    }
    SUBCASE("F04 a newly confirmed price settles before the stale manual form is rejected") {
        e.mock->statuses["REC-9"] = mk_fill("REC-9", "AAPL", Action::Buy, 5, 5, "99.00");
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, mf), engine::EngineError);
        today = e.ledger->get_order_by_id("ord-today");
        REQUIRE(today.has_value());
        CHECK_FALSE(today->manually_filled);
        CHECK(today->fill_price == px("99.00"));
    }
    CHECK(today->status == OrderStatus::Filled);
    CHECK_FALSE(today->tentative_fill_price);
    CHECK(e.ledger->list_order_fills(today->id).size() == 1);
    CHECK(e.ledger->list_order_fills(old_o.id).empty());

    // 2. Only authoritative evidence clears identity conflict before MarkCancelled.
    (void)mk_ord(e, "ord-idc", "IDC-1", "MSFT", Action::Buy, 1, "100.00", OrderStatus::NeedsReview);
    e.ledger->set_kv("identity_conflict:ord-idc", "identity_mismatch", e.ctx->now_iso());
    engine::ReviewRequest mc;
    mc.order_id = "ord-idc";
    mc.action = engine::ReviewAction::MarkCancelled;
    mc.idempotency_key = "ag-p3-3-mc";
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, mc), engine::EngineError);
    CHECK(e.ledger->get_kv("identity_conflict:ord-idc").has_value());
    auto pending = e.ledger->get_order_by_id("ord-idc");
    REQUIRE(pending.has_value());
    pending->user_cancel_requested = true;
    e.ledger->save_order(*pending);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("IDC-1", "MSFT", Action::Buy, 1, 0, nullptr, TradeStatus::Submitted));
    pending = e.ledger->get_order_by_id("ord-idc");
    REQUIRE(pending.has_value());
    REQUIRE(pending->status == OrderStatus::CancelPending);
    e.mock->statuses["IDC-1"] = mk_fill("IDC-1", "MSFT", Action::Buy, 1, 0, nullptr, TradeStatus::Cancelled);
    REQUIRE(engine::resolve_review_order(*e.ctx, mc).value("ok", false));
    CHECK_FALSE(e.ledger->get_kv("identity_conflict:ord-idc").has_value());

    // 3. R8-24: CustomEtf manual MarkFilled sell MUST call ctx.broker().get_quote() 0 times!
    storage::CustomEtf etf;
    etf.id = "etf-r824";
    etf.ticker = "MYETF";
    etf.name = "My ETF";
    storage::EtfConstituent c;
    c.symbol = "AAPL";
    c.target_weight_pct = ratio("100");
    c.shares = Shares::of(10);
    c.avg_cost = px("100.00");
    c.total_cost_basis = money("1000.00");
    etf.constituents.push_back(c);
    e.ledger->save_custom_etf(etf, e.ctx->now_iso());
    (void)mk_ord(e, "ord-etf-s", "ES-1", "AAPL", Action::Sell, 5, "110.00", OrderStatus::NeedsReview,
                 storage::LegType::CustomEtf, std::string("etf-r824"), 0, 1);
    std::atomic<int> quote_calls{0};
    e.mock->quote_hook = [&](const std::string&) -> std::optional<feeds::Quote> {
        ++quote_calls;
        return std::nullopt;
    };
    engine::ReviewRequest em;
    em.order_id = "ord-etf-s";
    em.action = engine::ReviewAction::MarkFilled;
    em.fill_price = px("110.00");
    em.filled_quantity = Shares::of(5);
    em.fee = money("0.00");
    em.idempotency_key = "r824-etf-s";
    REQUIRE(engine::resolve_review_order(*e.ctx, em).value("ok", false));
    CHECK(quote_calls.load() == 0);
}

TEST_CASE("W10-E5: R8-06 partial missing yd_quantity cap, R8-07 cancel hint forwarding, R8-27/AG-R8-P2-1 delete_custom_etf guard") {
    // 1. R8-06: TW partial missing yd_quantity for 2330 (while 2317 still has valid yd) preserves 2330's 1,000 cap!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        BrokerPosition p2330; p2330.symbol = "2330"; p2330.quantity = Shares::of(1500); p2330.yd_quantity = Shares::of(1000);
        BrokerPosition p2317; p2317.symbol = "2317"; p2317.quantity = Shares::of(2000); p2317.yd_quantity = Shares::of(2000);
        e.mock->positions = {p2330, p2317};
        const auto cap1 = engine::broker_sell_cap_status(*e.ctx, "2330", true);
        CHECK(cap1.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(cap1.cap == Shares::of(1000));

        // Next force refresh: 2330 yd_quantity disappears while 2317 still reports valid yd_quantity!
        p2330.yd_quantity.reset();
        e.mock->positions = {p2330, p2317};
        const auto cap2 = engine::broker_sell_cap_status(*e.ctx, "2330", true);
        CHECK(cap2.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(cap2.cap == Shares::of(1000));
        const auto cap3 = engine::broker_sell_cap_status(*e.ctx, "2330", false);
        CHECK(cap3.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(cap3.cap == Shares::of(1000));

        // 2. R8-07: safe_cancel forwards CancelTargetHint (symbol, action, quantity, order_date) to broker!
        const auto o = mk_ord(e, "ord-hnt", "HNT-1", "2330", Action::Buy, 1000, "1000.00", OrderStatus::Submitted);
        (void)engine::request_cancel_order(*e.ctx, o.id, "hint check");
        REQUIRE(e.mock->last_cancel_hint.has_value());
        CHECK(e.mock->last_cancel_hint->symbol == "2330");
        CHECK(e.mock->last_cancel_hint->action == "Buy");
        CHECK(e.mock->last_cancel_hint->quantity == 1000);
        CHECK(e.mock->last_cancel_hint->order_date == "2026-12-15");
    }

    // 3. R8-27 / AG-R8-P2-1: delete_custom_etf(transfer_shares_to_manual=false) on held ETF rejects BEFORE cancelling orders!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        storage::CustomEtf etf;
        etf.id = "etf-del";
        etf.ticker = "HOLD1";
        etf.name = "Held ETF";
        storage::EtfConstituent c;
        c.symbol = "AAPL";
        c.target_weight_pct = ratio("100");
        c.shares = Shares::of(10);
        c.avg_cost = px("100.00");
        c.total_cost_basis = money("1000.00");
        etf.constituents.push_back(c);
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        (void)mk_ord(e, "ord-etf-open", "EO-1", "AAPL", Action::Sell, 5, "120.00", OrderStatus::Submitted,
                     storage::LegType::CustomEtf, std::string("etf-del"), 0, 1);

        CHECK_THROWS_AS((void)engine::etf::delete_custom_etf(*e.ctx, "etf-del", false), engine::EngineError);
        CHECK(e.mock->cancel_calls == 0);
        const auto open = e.ledger->get_order_by_id("ord-etf-open");
        REQUIRE(open.has_value());
        CHECK(open->status == OrderStatus::Submitted);
    }
}

}  // TEST_SUITE
