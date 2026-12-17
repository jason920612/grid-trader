#pragma once

#include "m5fix_orders_support.hpp"
#include "engine/review_resolution.hpp"

namespace {
using namespace gt;
using namespace gt::broker;
using namespace gt::core;
using m4a::ny;
using m4a::money;
using m4a::px;
struct Book : m4a::Env {
    explicit Book(BrokerType type = BrokerType::ShioajiLive) : Env(type, ny("2026-12-15", 10, 0), false) {
        set_cash(money("50000"));
        settings.fee_rate_pct = {};
        settings.overflow_fee_rate_pct = {};
        settings.overflow_min_fee_usd = {};
        settings.taf_fee_per_share_usd = {};
        settings.taf_max_fee_usd = {};
        settings.sec_fee_rate_per_million = {};
        mock->quotes["NVDA"] = px("100");
    }
    storage::OrderRecord add(const std::string& id, int qty = 10, const char* limit = "110",
                             OrderStatus status = OrderStatus::Submitted, Action side = Action::Buy,
                             const std::string& bot = {}) {
        auto o = m4a::draft("NVDA", side, qty, limit);
        o.broker_type = ctx->account();
        o.id = id;
        o.leg_index = 0;
        o.broker_order_id = "BRK-" + id;
        o.status = status;
        o.submitted_et_date = ctx->session().et_date_str;
        o.effective_et_date = o.submitted_et_date;
        o.created_at = ctx->now_iso();
        o.updated_at = o.created_at;
        if (!bot.empty()) {
            o.bot_id = bot;
            o.cycle_count = 1;
            o.leg_type = storage::LegType::ManualBot;
        }
        ledger->save_order(o);
        return o;
    }
    BrokerTradeStatus echo(const storage::OrderRecord& o, TradeStatus status, int filled = 0,
                           const char* avg = nullptr, bool tentative = false) const {
        BrokerTradeStatus t;
        t.broker_order_id = o.broker_order_id;
        t.symbol = o.symbol;
        t.action = o.action;
        t.has_action = true;
        t.order_datetime_ms = clock.now_utc_ms();
        t.order_qty = o.quantity;
        t.status = status;
        t.filled_qty = Shares::of(filled);
        if (avg) t.avg_fill_price = px(avg);
        t.price_is_tentative = tentative;
        return t;
    }
    storage::OrderRecord current(const storage::OrderRecord& o) const { return ledger->get_order_by_id(o.id).value(); }
    Money cash() const { return ctx->pools().broker_cash_usd; }
    void reopen() {
        gw.reset();
        ctx.reset();
        ledger.reset();
        ledger = std::make_unique<storage::LedgerDb>(dir.path() / "grid_trader_test.db", settings.broker_type);
        rebuild();
    }
    engine::ReviewRequest review(const storage::OrderRecord& o, engine::ReviewAction action = engine::ReviewAction::MarkFilled) {
        auto row = current(o);
        if (row.status != OrderStatus::NeedsReview) {
            row.status = OrderStatus::NeedsReview;
            ledger->save_order(row);
        }
        engine::ReviewRequest r;
        r.action = action;
        r.order_id = row.id;
        return r;
    }
};
}  // namespace
