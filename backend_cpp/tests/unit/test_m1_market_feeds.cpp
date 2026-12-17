// M1 market unit tests, part 2: odd-lot pricing, rejection policy, corporate actions, Shioaji mapping and the
// concurrent quote board.
#include "doctest_include.hpp"

#include "market/corporate_actions.hpp"
#include "market/odd_lot_pricing.hpp"
#include "market/quote_board.hpp"
#include "market/reject_classifier.hpp"
#include "market/status_map.hpp"

#include <atomic>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using core::Px;

namespace {
Px px(const char* s) { return core::parse_px(s).value(); }
}  // namespace

TEST_SUITE("market.odd_lot") {
    TEST_CASE("BUY capped at common * 1.015, SELL floored at common * 0.99, stale books ignored") {
        market::OddLotQuote q;
        q.ask1 = px("102");
        q.bid1 = px("98");
        q.book_age_ms = 0;
        CHECK(market::odd_lot_limit_price_exact(core::Action::Buy, px("100"), px("100"), q) == "101.5");
        CHECK(market::tw_odd_lot_adjusted_limit(core::Action::Buy, px("100"), px("100"), q, "2330", std::nullopt,
                                                std::nullopt) == px("101.5"));
        CHECK(market::tw_odd_lot_adjusted_limit(core::Action::Buy, px("100"), px("100"), q, "2330", px("90"), px("101")) ==
              px("101"));
        CHECK(market::tw_odd_lot_adjusted_limit(core::Action::Sell, px("100"), px("100"), q, "2330", std::nullopt,
                                                std::nullopt) == px("99"));
        q.book_age_ms = 180'001;  // stale book, no recent print -> unchanged
        CHECK(market::tw_odd_lot_adjusted_limit(core::Action::Buy, px("100"), px("100"), q, "2330", std::nullopt,
                                                std::nullopt) == px("100"));
        q.last = px("100.5");
        q.trade_age_ms = 1'000;
        CHECK(market::odd_lot_limit_price_exact(core::Action::Buy, px("100"), px("100"), q) == "100.5");
        CHECK(market::odd_lot_limit_price_exact(core::Action::Buy, px("100"), px("100"), std::nullopt) == "100");
    }
    TEST_CASE("red-team P1-3: a negative book / print age is invalid (stale), never fresh") {
        market::OddLotQuote q;
        q.ask1 = px("102");
        q.bid1 = px("98");
        q.last = px("101");
        q.book_age_ms = -1;
        q.trade_age_ms = -5'000;
        CHECK(market::odd_lot_limit_price_exact(core::Action::Buy, px("100"), px("100"), q) == "100");
        CHECK(market::odd_lot_limit_price_exact(core::Action::Sell, px("100"), px("100"), q) == "100");
        CHECK(market::tw_odd_lot_adjusted_limit(core::Action::Buy, px("100"), px("100"), q, "2330", std::nullopt,
                                                std::nullopt) == px("100"));
        q.book_age_ms = 0;  // boundary: zero is valid
        CHECK(market::odd_lot_limit_price_exact(core::Action::Sell, px("100"), px("100"), q) == "99");
        q.book_age_ms = std::numeric_limits<std::int64_t>::min();
        q.trade_age_ms = 0;
        CHECK(market::odd_lot_limit_price_exact(core::Action::Buy, px("100"), px("100"), q) == "101");  // print only
    }
}

TEST_SUITE("market.rejects") {
    TEST_CASE("classification and back-off policy") {
        using RC = core::RejectCategory;
        CHECK(market::classify_rejection("可賣股數不足") == RC::InsufficientSellableQty);
        CHECK(market::classify_rejection("CA EXPIRED and market closed") == RC::CaExpired);  // first rule wins
        CHECK(market::classify_rejection("anything", " RATE_LIMITED ") == RC::RateLimited);
        CHECK(market::classify_rejection("order 4290 rejected") == RC::Other);  // no "429" substring heuristics
        const auto sell = market::decide_rejection(RC::Other, core::Action::Sell, 0, 3);
        CHECK(sell.backoff_sec == 120);
        CHECK_FALSE(sell.may_pause_bot);  // protective exits never pause the bot
        const auto buy = market::decide_rejection(RC::Other, core::Action::Buy, 4, 0);
        CHECK(buy.backoff_sec == 480);
        CHECK(buy.may_pause_bot);
        CHECK(market::decide_rejection(RC::Other, core::Action::Buy, 20, 0).backoff_sec == 600);
        const auto band = market::decide_rejection(RC::OutOfPriceBand, core::Action::Buy, 7, 0);
        CHECK((band.backoff_sec == 20 && !band.may_pause_bot && band.consecutive_buy_rejects == 7));
        CHECK(market::comp_requeue_delay_sec(RC::OutOfPriceBand, core::Action::Sell) == 60);
        CHECK(market::comp_requeue_delay_sec(RC::CaExpired, core::Action::Buy) == 300);
    }
}

TEST_SUITE("market.corp+status") {
    TEST_CASE("TPEx ExRrightsExDividendDate with ROC dates; classify only explicit cash dividends") {
        const auto payload = nlohmann::ordered_json::parse(
            R"([{"ExRrightsExDividendDate":"1151126","SecuritiesCompanyCode":"00679B","ExRrightsExDividend":"息"},
                {"ExRrightsExDividendDate":"1151127","SecuritiesCompanyCode":"6488","StockDividendRatio":"0.1"}])");
        const auto s = market::parse_ex_rights_schedule(payload);
        REQUIRE(s.size() == 2U);
        CHECK(s.at("00679B") == market::ExRightsRecord{"2026-11-26", "息"});
        CHECK(s.at("6488").kind == "權");
        CHECK(market::classify_corporate_action("00679b", "2026-11-26", s) == core::CorpActionKind::CashDividend);
        CHECK(market::classify_corporate_action("6488", "2026-11-27", s) == core::CorpActionKind::Rights);
        CHECK(market::classify_corporate_action("6488", "2026-11-28", s) == core::CorpActionKind::Unknown);
        CHECK(market::classify_corporate_action("6488", "2026-11-27", std::nullopt) == core::CorpActionKind::Unknown);
    }
    TEST_CASE("Inactive is never cancelled; 429 only from a structured status code") {
        using S = core::OrderStatus;
        CHECK(market::map_shioaji_status("Status.Inactive", core::Shares::of(0), core::Shares::of(3)) == S::Unknown);
        CHECK(market::map_shioaji_status("Inactive", core::Shares::of(1), core::Shares::of(3)) == S::PartiallyFilled);
        CHECK(market::map_shioaji_status("PartFilled", core::Shares::of(1), core::Shares::of(3)) == S::PartiallyFilled);
        CHECK(market::map_shioaji_status("Cancelled", core::Shares::of(0), core::Shares::of(3)) == S::Cancelled);
        const std::vector<std::string> timeout = {"TimeoutError", "OSError", "Exception", "BaseException"};
        CHECK(market::classify_place_order_exception(timeout) == market::PlaceErrorKind::Ambiguous);
        CHECK(market::classify_place_order_exception(timeout, 429) == market::PlaceErrorKind::RateLimited);
        const std::vector<std::string> sm = {"SystemMaintenance", "Exception"};
        CHECK(market::classify_place_order_exception(sm) == market::PlaceErrorKind::SystemMaintenance);
        CHECK(market::error_code_for_kind(market::PlaceErrorKind::OutcomeUnknown) == "outcome_unknown");
        CHECK(market::balance_fetch_ok(std::string_view("FetchStatus.Fetching")) ==
              std::pair<bool, std::string>{false, "FetchStatus.Fetching"});
        CHECK(market::balance_fetch_ok(std::nullopt).first);
    }
}

TEST_SUITE("market.quote_board") {
    TEST_CASE("Common and IntradayOdd boards are separate; simtrade never overwrites real prices") {
        market::QuoteBoard board;
        const core::Symbol tsmc("2330");
        market::TickUpdate t;
        t.close = px("612");
        t.volume = 3;
        t.ts_utc_ms = 10;
        // red-team P1-3: simtrade is a required explicit field; an update without it is rejected, never defaulted
        CHECK_FALSE(board.apply_tick(tsmc, core::OrderLot::Common, t));
        CHECK_FALSE(board.apply_bidask(tsmc, core::OrderLot::Common, market::BidAskUpdate{}));
        CHECK(board.rejected_missing_simtrade() == 2U);
        CHECK(board.slot_count() == 0U);  // nothing was created for the rejected updates
        t.simtrade = false;
        CHECK(board.apply_tick(tsmc, core::OrderLot::Common, t));
        market::TickUpdate odd = t;
        odd.close = px("613");
        CHECK(board.apply_tick(tsmc, core::OrderLot::IntradayOdd, odd));
        market::TickUpdate sim = t;
        sim.close = px("700");
        sim.simtrade = true;
        CHECK_FALSE(board.apply_tick(tsmc, core::OrderLot::Common, sim));
        market::BidAskUpdate simbook;
        simbook.simtrade = true;
        CHECK_FALSE(board.apply_bidask(tsmc, core::OrderLot::Common, simbook));
        CHECK(board.rejected_simtrade() == 2U);
        CHECK(board.rejected_missing_simtrade() == 2U);
        CHECK(board.snapshot(tsmc, core::OrderLot::Common)->last == px("612"));
        CHECK(board.snapshot(tsmc, core::OrderLot::IntradayOdd)->last == px("613"));
        CHECK_FALSE(board.snapshot(core::Symbol("0050"), core::OrderLot::Common).has_value());
        market::BidAskUpdate book;
        book.simtrade = false;
        for (std::size_t i = 0; i < market::kBookDepth; ++i) {
            book.bids[i] = market::BookLevel{Px::from_raw(6'120'000 - static_cast<std::int64_t>(i) * 10'000), 10};
            book.asks[i] = market::BookLevel{Px::from_raw(6'130'000 + static_cast<std::int64_t>(i) * 10'000), 20};
        }
        CHECK_FALSE(board.apply_bidask(tsmc, core::OrderLot::Common, book));
        book.ts_utc_ms = 20;
        CHECK(board.apply_bidask(tsmc, core::OrderLot::Common, book));
        const auto snap = board.snapshot(tsmc, core::OrderLot::Common).value();
        CHECK((snap.has_trade && snap.has_book && snap.version == 2U));
        CHECK(snap.asks[4].price == px("617"));
        CHECK(board.slot_count() == 2U);
    }
    TEST_CASE("seqlock readers never observe a torn snapshot under concurrent writers") {
        market::QuoteBoard board;
        const core::Symbol sym("0050");
        std::atomic<bool> stop{false};
        std::atomic<std::int64_t> reads{0};
        std::atomic<std::int64_t> torn{0};
        std::vector<std::thread> writers;
        for (int w = 0; w < 2; ++w) {
            writers.emplace_back([&board, &sym, w] {
                for (std::int64_t k = 1; k <= 20'000; ++k) {
                    const std::int64_t v = k * 10 + w;
                    market::TickUpdate t;
                    t.close = t.open = t.high = t.low = Px::from_raw(v);
                    t.volume = v;
                    t.ts_utc_ms = v;
                    t.simtrade = false;
                    board.apply_tick(sym, core::OrderLot::Common, t);
                }
            });
        }
        std::vector<std::thread> readers;
        for (int r = 0; r < 3; ++r) {
            readers.emplace_back([&] {
                while (!stop.load()) {
                    const auto s = board.snapshot(sym, core::OrderLot::Common);
                    if (!s) continue;
                    const std::int64_t v = s->last.raw();
                    if (s->open.raw() != v || s->high.raw() != v || s->low.raw() != v || s->last_volume != v ||
                        s->trade_ts_ms != v) {
                        torn.fetch_add(1);
                    }
                    reads.fetch_add(1);
                }
            });
        }
        for (auto& w : writers) w.join();
        stop.store(true);
        for (auto& r : readers) r.join();
        CHECK(torn.load() == 0);
        CHECK(reads.load() > 0);
        // M3 P1-6: interleaved writers - a tick older than the slot's last trade is rejected, never applied
        const auto last = board.snapshot(sym, core::OrderLot::Common).value();
        CHECK(last.version + board.rejected_out_of_order() == 40'000U);
        CHECK(last.trade_ts_ms == 200'001);  // the newest tick ever offered (writer 1, k = 20'000) always lands
    }
}
