// M4-C1 Telegram formatting: byte-exact port of backend/notifier.py (+ the main.py texts) for TW and US accounts,
// HTML escaping, Python value semantics (truthiness / absent-vs-null defaults / f"{x:,.2f}" on the exact binary value)
// and the Phase 20 market-semantic sweep of test_market_semantic_wording.py over all 7 accounts.
#include "doctest_include.hpp"

#include "notify/format.hpp"
#include "notify/py_format.hpp"
#include "phase20_wording.hpp"

#include <algorithm>
#include <set>

using namespace gt;
using notify::Json;

namespace {

// Every kind compared in notifier._format_event_body (test_market_semantic_wording._notifier_kinds).
const std::vector<std::string> kPythonKinds{
    "compensation_queued", "manual_intent_rolled", "manual_intent_expired", "trailing_exit_started",
    "trailing_exit_reverted", "disposition_buy_hold", "disposition_buy_resumed", "disposition_reserve_failed",
    "ex_dividend_adjusted", "corporate_action_paused", "corporate_action_buy_paused", "compensation_waiting_retry",
    "compensation_expired", "trailing_stop_comp_released", "order_staged", "order_withdrawn", "order_submitted",
    "order_partial_filled", "order_cancelled", "order_filled", "order_unknown", "order_needs_review", "order_expired",
    "market_closure_observed", "market_closure_recovered", "ca_expiry_warning", "ca_expired_alert",
    "late_fill_recovered", "cash_overdraft_alert", "sell_overfill_alert", "bot_paused_rejections",
    "bot_auto_recovered", "bot_eval_error", "bot_eval_recovered", "trailing_stop_unfilled_alert",
    "quote_untradable_alert", "reconcile_recovered", "buy_blocked_insufficient_cash", "buy_cash_recovered",
    "buy_cash_block_expired", "order_price_corrected", "order_tentative_finalized", "order_rejected",
    "broker_unhealthy_alert", "broker_recovered_alert", "cancel_failed_alert", "corrupt_row_quarantined",
    "corrupt_bot_row_detected", "corrupt_custom_etf_row_detected", "corrupt_manual_position_row_detected",
    "custom_etf_traded", "compensation_partial_shortfall", "compensation_failed", "etf_bot_basket_sent",
    "etf_bot_basket_queued", "custom_etf_queued"};
// M4 audit P1-6 + Wave 0 V-P1-10: C++-only engine/monitor alert kinds
const std::vector<std::string> kCppKinds{"kill_switch_engaged",
                                         "kill_switch_released",
                                         "corporate_action_buy_resumed",
                                         "rolled_comp_duplicate_order_alert",
                                         "cash_reconciled",
                                         "reconcile_mismatch_alert",
                                         "reconcile_recovered_alert",
                                         "unknown_order_bound",
                                         "corrupt_order_row_detected",
                                         "corrupt_comp_row_detected",
                                         "corrupt_protection_row_detected",
                                         "startup_recovery_corrupt_orders",
                                         "open_mkt_reprice_failed",
                                         "open_mkt_reprice_partial_alert",
                                         "position_protection_blocked",
                                         "position_protection_triggered",
                                         "position_protection_failed"};
const std::set<std::string> kTwOnlyEvents{"disposition_buy_hold", "disposition_buy_resumed", "disposition_reserve_failed",
                                          "ex_dividend_adjusted", "corporate_action_paused", "corporate_action_buy_paused"};
const std::set<std::string> kShioajiOnlyEvents{"ca_expiry_warning", "ca_expired_alert"};
const std::vector<core::BrokerType> kAllAccounts{core::BrokerType::PaperTw,    core::BrokerType::ShioajiTwSim,
                                                 core::BrokerType::ShioajiTwLive, core::BrokerType::Paper,
                                                 core::BrokerType::ShioajiSim, core::BrokerType::ShioajiLive,
                                                 core::BrokerType::Ibkr};

std::string id(core::BrokerType b) { return std::string(core::to_string(b)); }

// test_market_semantic_wording._neutral_event
Json neutral_event(const std::string& kind, const std::string& acct, const std::string& action) {
    Json order = {{"symbol", "SYM"},     {"action", action},     {"quantity", 10},          {"filled_quantity", 4},
                  {"limit_price", 12.5}, {"fill_price", 12.5},   {"notional_usd", 125.0},   {"fee_usd", 1.0},
                  {"leg_type", "tranche"}, {"broker_order_id", "B-1"}, {"note", "N"}};
    Json legs = Json::array({Json{{"symbol", "SYM"}, {"action", action}, {"quantity", 10}, {"limit_price", 12.5}, {"status", "filled"}}});
    return Json{{"event", kind},
                {"account_id", acct},
                {"symbol", "SYM"},
                {"bot_name", "BOT"},
                {"ticker", "TKR"},
                {"action", action},
                {"order", order},
                {"legs", legs},
                {"item", Json{{"symbol", "SYM"}, {"action", action}, {"resolution_note", "N"}}},
                {"compensation", Json{{"symbol", "SYM"}, {"action", action}, {"quantity", 10}, {"scheduled_open_tw", "SCHED"}, {"reason", "R"}}},
                {"old_price", 12.0},
                {"new_price", 12.5},
                {"planned_qty", 10},
                {"sent_qty", 4},
                {"delta_qty", 1},
                {"held_shares", 10},
                {"untradable_minutes", 6}};
}

std::string fmt(const Json& ev) { return notify::format_event_telegram_html(ev).value_or("<none>"); }

Json with(Json ev, const std::string& acct) {
    ev["account_id"] = acct;
    return ev;
}

}  // namespace

TEST_SUITE("m4c_notify_format") {
    TEST_CASE("every notifier.py and C++ engine kind is rendered; unknown kinds are silent") {
        std::set<std::string> expected(kPythonKinds.begin(), kPythonKinds.end());
        expected.insert(kCppKinds.begin(), kCppKinds.end());
        CHECK(kPythonKinds.size() == 56);
        const auto& got = notify::supported_event_kinds();
        CHECK(std::set<std::string>(got.begin(), got.end()) == expected);
        CHECK(std::is_sorted(got.begin(), got.end()));
        CHECK_FALSE(notify::format_event_telegram_html(Json{{"event", "bot_created"}, {"account_id", "paper"}}));
        CHECK_FALSE(notify::format_event_telegram_html(Json{{"event", 5}}));
        CHECK_FALSE(notify::format_event_telegram_html(Json::array()));
        CHECK_FALSE(notify::format_event_telegram_html(Json{{"account_id", "paper"}}));
        // no account id / label -> body only (no badge)
        CHECK(fmt(Json{{"event", "bot_auto_recovered"}, {"bot_name", "B"}, {"reason", "R"}}) ==
              "<b>[✅ 機器人已自動安全恢復]</b> B：R");
    }

    TEST_CASE("orders: byte-exact TW (SinoPac TW live) and US (paper / IBKR) texts") {
        const std::string tw = "<b>【🔴 永豐台股實盤】</b>\n";
        const std::string us = "<b>【紙上模擬】</b>\n";
        auto ev = [](const char* kind, const char* acct) { return neutral_event(kind, acct, "BUY"); };
        CHECK(fmt(ev("order_submitted", "shioaji_tw_live")) == tw + "<b>[券商委託已送出 · 等待成交]</b> SYM BUY 10 股 @ 限價 NT$12.50");
        CHECK(fmt(ev("order_submitted", "paper")) == us + "<b>[模擬委託已掛出 · 等待成交]</b> SYM BUY 10 股 @ 限價 $12.50");
        CHECK(fmt(ev("order_partial_filled", "shioaji_tw_live")) == tw + "<b>[券商部分成交回報]</b> SYM BUY 累計 4/10 股 @ NT$12.50");
        CHECK(fmt(ev("order_partial_filled", "paper")) == us + "<b>[模擬撮合部分成交回報]</b> SYM BUY 累計 4/10 股 @ $12.50");
        CHECK(fmt(ev("order_filled", "shioaji_tw_live")) ==
              tw + "<b>[寬網格自動成交]</b> SYM BUY 10 股 @ NT$12.50\n金額：NT$125.00（費用 NT$1.00）");
        Json etf = ev("order_filled", "ibkr");
        etf["order"]["leg_type"] = "custom_etf";
        etf["order"]["notional_usd"] = 1234567.891;
        etf["order"]["fill_price"] = 2.675;  // binary 2.67499999...: CPython prints 2.67
        CHECK(fmt(etf) == "<b>【🟣 IBKR】</b>\n<b>[🏛️ 自組 ETF 成交]</b> SYM BUY 10 股 @ $2.67\n金額：$1,234,567.89（費用 $1.00）");
        Json spot = ev("order_filled", "paper_tw");
        spot["order"]["leg_type"] = "spot";
        spot["order"]["fill_price"] = nullptr;  // falls back to limit_price
        CHECK(fmt(spot) == "<b>【台股紙上模擬】</b>\n<b>[現股手動成交]</b> SYM BUY 10 股 @ NT$12.50\n金額：NT$125.00（費用 NT$1.00）");
        Json cancelled = ev("order_cancelled", "shioaji_tw_live");
        cancelled["reason"] = "使用者撤單";
        CHECK(fmt(cancelled) == tw + "<b>[券商委託已撤單／過期]</b> SYM BUY 10 股（使用者撤單）");
        cancelled["reason"] = nullptr;  // .get('reason', '') with an explicit None -> esc(None) == ""
        CHECK(fmt(cancelled) == tw + "<b>[券商委託已撤單／過期]</b> SYM BUY 10 股（）");
        CHECK(fmt(ev("order_cancelled", "paper")) == us + "<b>[模擬委託已撤單／過期]</b> SYM BUY 10 股（）");
        Json expired = ev("order_expired", "paper");
        expired["reason"] = "收盤失效";
        CHECK(fmt(expired) == us + "<b>[收盤自然失效 · 已本機結案]</b> SYM BUY 已成交 4/10 股 @ 限價 $12.50\n說明：收盤失效");
        expired["order"].erase("filled_quantity");  // .get('filled_quantity', 0)
        CHECK(fmt(with(expired, "shioaji_tw_live")) ==
              tw + "<b>[收盤自然失效 · 已本機結案]</b> SYM BUY 已成交 0/10 股 @ 限價 NT$12.50\n說明：收盤失效");
        CHECK(fmt(ev("order_unknown", "shioaji_tw_live")) == tw + "<b>[⚠️ 委託狀態不明 · 已鎖定批次]</b> SYM BUY 10 股\n說明：N");
        CHECK(fmt(ev("unknown_order_bound", "shioaji_tw_live")) ==
              tw + "<b>[✅ 委託狀態已自動對帳確認]</b> SYM BUY 10 股\n單號：B-1｜系統已自動綁定並恢復追蹤，無需人工操作");
        CHECK(fmt(Json{{"event", "corrupt_protection_row_detected"}, {"account_id", "shioaji_tw_live"}, {"symbol", "0050"}})
                  .find("持倉止盈止損規則異常列警示") != std::string::npos);
        CHECK(fmt(Json{{"event", "corrupt_order_row_detected"}, {"account_id", "shioaji_live"}, {"order_id", "ord-1"}, {"symbol", "NVDA"}})
                  .find("委託帳本異常列警示") != std::string::npos);
        CHECK(fmt(Json{{"event", "corrupt_comp_row_detected"}, {"account_id", "shioaji_live"}, {"comp_id", "comp-1"}, {"symbol", "NVDA"}})
                  .find("預約補償佇列異常列警示") != std::string::npos);
        CHECK(fmt(Json{{"event", "startup_recovery_corrupt_orders"}, {"account_id", "shioaji_live"}, {"reason", "損毀 1 筆"}})
                  .find("啟動復原異常") != std::string::npos);
        CHECK(fmt(Json{{"event", "open_mkt_reprice_failed"}, {"account_id", "shioaji_live"}, {"symbol", "NVDA"}, {"action", "SELL"}, {"quantity", 5}, {"reason", "拒單"}})
                  .find("開盤市價追價補單失敗") != std::string::npos);
        CHECK(fmt(Json{{"event", "open_mkt_reprice_partial_alert"}, {"account_id", "shioaji_live"}, {"symbol", "NVDA"}, {"action", "SELL"}, {"sent_quantity", 3}, {"unsent_quantity", 2}, {"reason", "部分送出"}})
                  .find("開盤市價追價僅部分送出") != std::string::npos);
        Json rej = neutral_event("order_rejected", "shioaji_tw_live", "SELL");
        CHECK(fmt(rej) == tw + "<b>[⚠️ 券商拒單回報]</b> SYM SELL 10 股\n原因：N");
        rej["message"] = "餘額不足";
        CHECK(fmt(with(rej, "paper")) == us + "<b>[⚠️ 模擬撮合拒單回報]</b> SYM SELL 10 股\n原因：餘額不足");
        CHECK(fmt(ev("order_needs_review", "paper")) ==
              us + "<b>[⚠️ 跨日未決委託 · 需人工核對]</b> SYM BUY 10 股（單號 B-1）\n說明：");
        CHECK(fmt(ev("late_fill_recovered", "paper")) == us + "<b>[⚠️ 終態委託晚到成交已補入帳]</b> SYM BUY 補入 1 股（累計 4/10）");
        CHECK(fmt(ev("order_price_corrected", "shioaji_tw_live")) ==
              tw + "<b>[成交均價明細校正]</b> SYM BUY 成交價由 NT$12.0000 校正為 NT$12.5000");
        CHECK(fmt(ev("compensation_queued", "shioaji_tw_live")) ==
              tw + "<b>[台股預約委託排隊]</b> SYM BUY 10股\n預計執行：SCHED（08:30 起掛出 ROD 限價單，未成交每日續掛）\n說明：R");
        CHECK(fmt(ev("compensation_queued", "paper")) ==
              us + "<b>[非正規盤補償排隊]</b> SYM BUY 10股\n預計執行：SCHED（美股正規盤開盤後以限價送出，未成交每日續掛）\n說明：R");
        Json rolled{{"event", "manual_intent_rolled"}, {"account_id", "shioaji_tw_live"},
                    {"compensation", Json{{"symbol", "2330"}}}, {"reason", "未成交續掛"}};
        CHECK(fmt(rolled) == tw + "<b>[手動委託未成交 · 次一交易日自動續掛]</b> 2330 未成交續掛");
        CHECK(fmt(with(rolled, "paper")) == us + "<b>[手動委託未成交 · 次一交易日自動續掛]</b> 2330 未成交續掛");
    }

    TEST_CASE("cancel_failed_alert points SinoPac live users to 大戶投, sim / paper to App 歷史委託, IBKR to its platform") {
        for (const auto& [acct, place] : std::vector<std::pair<std::string, std::string>>{
                 {"shioaji_live", "永豐大戶投 App"}, {"shioaji_tw_live", "永豐大戶投 App"}, {"shioaji_sim", "App 歷史委託"},
                 {"shioaji_tw_sim", "App 歷史委託"}, {"paper", "App 歷史委託"}, {"ibkr", "IBKR 交易平台"}}) {
            const std::string html = fmt(neutral_event("cancel_failed_alert", acct, "SELL"));
            CHECK(html.find("<b>[🚨 撤單多次失敗 · 請立即至" + place + "確認]</b> SYM SELL 10 股（單號 B-1）\n原因：") != std::string::npos);
            CHECK((html.find("大戶投") != std::string::npos) == (acct == "shioaji_live" || acct == "shioaji_tw_live"));
        }
    }

    TEST_CASE("protections, typhoon, corporate actions, bot cooldown: byte-exact") {
        const Json base{{"bot_name", "BOT"}, {"symbol", "SYM"}, {"reason", "R"}};
        auto ev = [&base](const char* kind, const char* acct) {
            Json e = base;
            e["event"] = kind;
            e["account_id"] = acct;
            return fmt(e);
        };
        const std::string tw = "<b>【永豐台股模擬】</b>\n";
        const std::string us = "<b>【永豐模擬】</b>\n";
        CHECK(ev("bot_paused_rejections", "shioaji_tw_sim") == tw + "<b>[⚠️ 機器人連續拒單進入冷卻]</b> BOT：R");
        CHECK(ev("bot_paused_rejections", "shioaji_sim") == us + "<b>[⚠️ 機器人連續拒單進入冷卻]</b> BOT：R");
        CHECK(ev("corporate_action_paused", "shioaji_tw_sim") == tw + "<b>[⚠️ 除權／股數變動 · 機器人已暫停待確認]</b> BOT：R");
        CHECK(ev("corporate_action_buy_paused", "shioaji_tw_sim") ==
              tw + "<b>[⚠️ 參考價異動未列預告 · 僅暫停買進（停利照常）]</b> BOT：R");
        CHECK(ev("corporate_action_buy_resumed", "shioaji_tw_sim") == tw + "<b>[✅ 除息確認 · 自動恢復買進]</b> BOT：R");
        CHECK(ev("rolled_comp_duplicate_order_alert", "shioaji_sim") == us + "<b>[🚨 延遲成交 · 續掛單可能重複成交]</b> SYM：R");
        CHECK(ev("ex_dividend_adjusted", "shioaji_tw_sim") == tw + "<b>[💰 除息價位等比換算]</b> BOT：R");
        CHECK(ev("disposition_buy_hold", "shioaji_tw_sim") == tw + "<b>[⚠️ 處置股暫停買進 · 意圖保留]</b> SYM：R");
        CHECK(ev("disposition_buy_resumed", "shioaji_tw_sim") == tw + "<b>[✅ 解除處置 · 自動恢復買進]</b> SYM：R");
        CHECK(ev("disposition_reserve_failed", "shioaji_tw_sim") == tw + "<b>[🚨 處置股預收券失敗 · 賣單未送出]</b> SYM：R");
        CHECK(ev("market_closure_observed", "shioaji_tw_sim") == tw + "<b>[🌀 偵測到台股臨時休市 · 預約單已順延]</b> R");
        CHECK(ev("market_closure_observed", "shioaji_sim") == us + "<b>[🌀 偵測到美股臨時休市 · 預約單已順延]</b> R");
        CHECK(ev("market_closure_recovered", "shioaji_tw_sim") == tw + "<b>[✅ 台股今日實際有開市 · 已撤銷休市判定並恢復]</b> R");
        CHECK(ev("market_closure_recovered", "shioaji_sim") == us + "<b>[✅ 美股今日實際有開市 · 已撤銷休市判定並恢復]</b> R");
        CHECK(ev("trailing_exit_started", "shioaji_sim") == us + "<b>[🛡️ 移動停利出場中]</b> BOT：R");
        CHECK(ev("ca_expired_alert", "shioaji_sim") == us + "<b>[🚨 永豐 CA 憑證已過期 · 無法下單]</b> R");
        // reason absent -> the Phase 20 default; an explicit null -> "" (dict.get default only applies when absent)
        Json blocked{{"event", "buy_blocked_insufficient_cash"}, {"account_id", "shioaji_live"}, {"symbol", "SYM"}};
        CHECK(fmt(blocked) == "<b>【🔴 永豐實盤】</b>\n<b>[🛡️ 防違約買進攔截] SYM</b>\n交割戶可用美元不足，已阻擋買單防止違約\n"
                              "說明：賣出與停利不受影響，待資金到位或對帳恢復後將自動解除。");
        blocked["account_id"] = "paper_tw";
        blocked["symbol"] = "";
        CHECK(fmt(blocked) == "<b>【台股紙上模擬】</b>\n<b>[🛡️ 防違約買進攔截]</b>\n模擬交割戶可用台幣不足，已阻擋買單防止違約\n"
                              "說明：賣出與停利不受影響，待資金到位或對帳恢復後將自動解除。");
        blocked["reason"] = nullptr;
        CHECK(fmt(blocked).find("</b>\n\n說明：") != std::string::npos);
        CHECK(fmt(Json{{"event", "buy_cash_recovered"}, {"account_id", "shioaji_tw_sim"}}) ==
              tw + "<b>[✅ 買進資金安全閘門已自動恢復]</b> 模擬交割戶可用台幣已足夠，自動恢復買進功能");
        CHECK(fmt(Json{{"event", "cash_overdraft_alert"}, {"account_id", "shioaji_tw_live"}, {"message", "M"}}) ==
              "<b>【🔴 永豐台股實盤】</b>\n<b>[🚨 交割戶帳上現金透支警示]</b> M");
        CHECK(fmt(Json{{"event", "reconcile_recovered"}, {"account_id", "paper"}}) == "<b>【紙上模擬】</b>\n<b>[✅ 模擬帳本對帳已恢復一致]</b> ");
        CHECK(fmt(Json{{"event", "reconcile_recovered"}, {"account_id", "ibkr"}, {"message", "OK"}}) ==
              "<b>【🟣 IBKR】</b>\n<b>[✅ 券商 API 對帳已恢復一致]</b> OK");
        CHECK(fmt(Json{{"event", "broker_unhealthy_alert"}, {"account_id", "paper"}, {"message", "M"}}) ==
              "<b>【紙上模擬】</b>\n<b>[🚨 模擬撮合連線異常 · 暫停送單]</b> M");
        Json comp_exp{{"event", "compensation_expired"}, {"account_id", "shioaji_sim"},
                      {"item", Json{{"symbol", "SYM"}, {"action", "buy"}, {"resolution_note", "N"}}}};
        CHECK(fmt(comp_exp) == us + "<b>[開盤買進補償收盤過期]</b> SYM N");
        comp_exp["stale"] = true;
        CHECK(fmt(comp_exp) == us + "<b>[⚠️ 預約開盤單逾期失效 · 未送單]</b> SYM N");
        Json shortfall{{"event", "compensation_partial_shortfall"}, {"account_id", "shioaji_tw_live"}, {"symbol", "2330"},
                       {"action", "sell"}, {"planned_qty", 12000}, {"sent_qty", 2000}, {"remainder_comp_id", "comp-1"}};
        CHECK(fmt(shortfall) == "<b>【🔴 永豐台股實盤】</b>\n<b>[⚠️ 台股拆單補償部分送出：2330 賣出]</b>\n"
                                "原計畫 12,000 股｜已送出 2,000 股｜尚餘 10,000 股已重排補償佇列 (comp-1)");
        CHECK(fmt(Json{{"event", "compensation_failed"}, {"account_id", "shioaji_sim"}, {"item", Json{{"symbol", "S"}, {"action", "x"}, {"quantity", 1500}}}}) ==
              us + "<b>[⚠️ 預約開盤補償單失敗：S X 1,500 股]</b>\n原因：未知原因\n請至 App 確認是否需調整限價或重新下單。");
    }

    TEST_CASE("custom ETF and ETF-bot baskets: byte-exact TW and US") {
        Json traded{{"event", "custom_etf_traded"}, {"account_id", "ibkr"}, {"ticker", "TKR"}, {"action", "buy"},
                    {"planned_count", 2}, {"filled_count", 1}, {"submitted_count", 1}, {"message", "M&M"},
                    {"legs", Json::array({Json{{"symbol", "AAA"}, {"action", "BUY"}, {"quantity", 10}, {"fill_price", 12.5}, {"status", "filled"}},
                                          Json{{"symbol", "BBB"}, {"action", "BUY"}, {"quantity", 5}, {"limit_price", 3.333}, {"status", "submitted"}}})}};
        CHECK(fmt(traded) == "<b>【🟣 IBKR】</b>\n<b>[🏛️ 自組 ETF TKR 買進]</b>\n計畫 2｜成交 1｜已送出 1｜未送/略過 0｜不明 0｜拒單 0\n"
                             "• AAA BUY 10股 @ $12.50 [filled]\n• BBB BUY 5股 @ $3.33 [submitted]\nM&amp;M");
        traded["unknown_count"] = 1;
        CHECK(fmt(traded).find("<b>[⚠️ 自組 ETF TKR 買進 · 含狀態不明委託]</b>\n") != std::string::npos);
        traded.erase("unknown_count");
        traded["aborted_reason"] = " 中止 ";
        traded.erase("planned_count");  // len(legs)
        CHECK(fmt(traded).find("<b>[⚠️ 自組 ETF TKR 買進 · 籃子中途已中止]</b>\n計畫 2｜") != std::string::npos);
        Json queued{{"event", "custom_etf_queued"}, {"account_id", "shioaji_tw_sim"}, {"ticker", "TKR"}, {"action", "SELL"},
                    {"legs", Json::array({Json{{"symbol", "0050"}, {"action", "SELL"}, {"quantity", 1000}, {"limit_price", 150}}})}};
        CHECK(fmt(queued) == "<b>【永豐台股模擬】</b>\n<b>[🕒 自組 ETF TKR 賣出 · 已排入開盤補償佇列（1 檔）]</b>\n"
                             "預計執行：下次台股開盤（08:30 起掛出 ROD 限價單，未成交每日續掛）\n• 0050 SELL 1000股（參考價 NT$150.00）");
        queued["account_id"] = "shioaji_sim";
        queued["legs"][0]["symbol"] = "VOO";
        CHECK(fmt(queued) == "<b>【永豐模擬】</b>\n<b>[🕒 自組 ETF TKR 賣出 · 已排入開盤補償佇列（1 檔）]</b>\n"
                             "預計執行：下次美股開盤（美股正規盤開盤後以限價送出，未成交每日續掛）\n• VOO SELL 1000股（參考價 $150.00）");
        Json sent{{"event", "etf_bot_basket_sent"}, {"account_id", "shioaji_tw_live"}, {"bot_name", "B"}, {"ticker", "T"},
                  {"action", "BUY"}, {"unknown", true},
                  {"legs", Json::array({Json{{"symbol", "2330"}, {"quantity", 1}, {"fill_price", 600}, {"status", "filled"}},
                                        Json{{"symbol", "0050"}, {"quantity", 2}, {"limit_price", 150.25}, {"status", "weird"}},
                                        Json{{"symbol", "006208"}, {"quantity", 3}, {"limit_price", 100}}})}};
        CHECK(fmt(sent) == "<b>【🔴 永豐台股實盤】</b>\n<b>[⚠️ 自組 ETF 機器人買進]</b> B（T）\n• 2330 買進 1 股 @ NT$600.00 [成交]\n"
                           "• 0050 買進 2 股 @ NT$150.25 [weird]\n• 006208 買進 3 股 @ NT$100.00 []");
        Json bq{{"event", "etf_bot_basket_queued"}, {"account_id", "shioaji_tw_live"}, {"bot_name", "B"}, {"ticker", "T"},
                {"action", "SELL"}, {"scheduled_open_tw", "12/08 08:30"}, {"message", "x"},
                {"legs", Json::array({Json{{"symbol", "2330"}, {"quantity", 1}, {"limit_price", 600}}})}};
        CHECK(fmt(bq) == "<b>【🔴 永豐台股實盤】</b>\n<b>[自組 ETF 機器人整籃排隊]</b> B（T）\n"
                         "預計執行：12/08 08:30（08:30 起依今日參考價重新檢核淨值後掛出 ROD）\n說明：x\n• 2330 賣出 1 股 @ NT$600.00");
        bq["action"] = "BUY";
        CHECK(fmt(bq).find("（09:00 開盤出現真實成交後重新檢核淨值再送單）") != std::string::npos);
        bq["account_id"] = "paper";
        CHECK(fmt(bq) == "<b>【紙上模擬】</b>\n<b>[自組 ETF 機器人整籃排隊]</b> B（T）\n預計執行：12/08 08:30（美股開盤後重新檢核淨值再送單）\n"
                         "說明：x\n• 2330 買進 1 股 @ $600.00");
        // legs[:12]
        Json many = sent;
        many["legs"] = Json::array();
        for (int i = 0; i < 20; ++i) many["legs"].push_back(Json{{"symbol", "S" + std::to_string(i)}, {"quantity", 1}});
        const std::string many_html = fmt(many);
        CHECK(std::count(many_html.begin(), many_html.end(), '\n') == 13);  // badge + title + 12 legs
        CHECK(many_html.ends_with("• S11 買進 1 股 @ NT$0.00 []"));
    }

    TEST_CASE("kill switch, cash auto-sync, reconcile mismatch / recovered, test message and startup (main.py texts)") {
        Json payload{{"event", "kill_switch_engaged"}, {"persisted", false}, {"reason", "manual"},
                     {"sweep", Json{{"cancelled", 2}, {"cancel_pending", 1}, {"failed", 1}}}};
        const engine::EngineEvent engaged{"kill_switch_engaged", payload};
        CHECK(notify::format_event_telegram_html(engaged, core::BrokerType::ShioajiTwLive, "永豐台股實盤").value() ==
              "<b>【🔴 永豐台股實盤】</b>\n<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 2 筆、撤單確認中 1 筆、失敗 2 筆\n"
              "⚠️ 警告：寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）；有 1 筆在途委託撤單失敗，請立即登入券商 App 手動確認");
        payload["persisted"] = true;
        payload["persist_error"] = "x";
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"kill_switch_engaged", payload}, core::BrokerType::Paper, "").value() ==
              "<b>【美股紙上模擬】</b>\n<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 2 筆、撤單確認中 1 筆、失敗 1 筆\n"
              "⚠️ 警告：有 1 筆在途委託撤單失敗，請至歷史委託手動確認");
        payload["sweep"] = Json{{"cancelled", 0}, {"cancel_pending", 0}, {"failed", 0}};
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"kill_switch_engaged", payload}, core::BrokerType::Ibkr, "").value() ==
              "<b>【🟣 IBKR】</b>\n<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 0 筆、撤單確認中 0 筆、失敗 0 筆");
        payload["persisted"] = false;
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"kill_switch_engaged", payload}, core::BrokerType::Ibkr, "").value().ends_with(
            "失敗 1 筆\n⚠️ 警告：寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）：x"));
        // payload without "event" -> the EngineEvent type is the kind
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"kill_switch_released", Json::object()}, core::BrokerType::ShioajiLive, "").value() ==
              "<b>【🔴 永豐美股實盤】</b>\n<b>[✅ 帳號急停已解除]</b> 此帳號恢復監控與交易。");

        const Json synced{{"event", "cash_reconciled"}, {"auto_synced", true}, {"message", "已自動對齊券商台幣餘額 NT$1,000.00"}};
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"cash_reconciled", synced}, core::BrokerType::ShioajiTwSim, "永豐台股模擬").value() ==
              "<b>【永豐台股模擬】</b>\n<b>[券商資金自動對齊]</b> 已自動對齊券商台幣餘額 NT$1,000.00");
        CHECK(notify::format_cash_auto_synced_html(core::BrokerType::ShioajiTwSim, "", "a<b") ==
              "<b>【永豐台股模擬】</b>\n<b>[券商資金自動對齊]</b> a&lt;b");
        Json manual = synced;
        manual["manual_bank_sync"] = true;  // the manual bank sync is never pushed (main.py)
        CHECK_FALSE(notify::format_event_telegram_html(engine::EngineEvent{"cash_reconciled", manual}, core::BrokerType::ShioajiTwSim, ""));
        CHECK_FALSE(notify::format_event_telegram_html(
            engine::EngineEvent{"cash_reconciled", Json{{"event", "cash_reconciled"}, {"auto_synced", true}}}, core::BrokerType::ShioajiTwSim, ""));

        const Json recon_tw{{"status", "mismatch"},
                            {"message", "⚠️ 券商 API 對帳異常：庫存不符 1 檔"},
                            {"mismatches", Json::array({Json{{"symbol", "2330"}, {"local_shares", 1000}, {"broker_shares", 2000}, {"diff_shares", 1000}}})},
                            {"cash", Json{{"supported", true}, {"status", "mismatch"}, {"broker_total_cash_usd", 1234567.5},
                                          {"local_expected_broker_usd", 1000000}, {"adjusted_diff_usd", -234.567}, {"diff_usd", 5}}}};
        CHECK(notify::format_reconcile_mismatch_html(core::BrokerType::ShioajiTwLive, "", recon_tw) ==
              "<b>【🔴 永豐台股實盤】</b>\n<b>[⚠️ 券商 API 定期對帳異常]</b>\n⚠️ 券商 API 對帳異常：庫存不符 1 檔\n"
              "• 庫存 2330：本機 1000 股 vs 券商 2000 股（差 +1000）\n"
              "• 資金：券商 NT$1,234,567.50 vs 本機預期 NT$1,000,000.00（差 -234.57）");
        Json recon_us = recon_tw;
        recon_us["mismatches"] = Json::array({Json{{"symbol", "SYM"}, {"local_shares", 10}, {"broker_shares", 10.5}, {"diff_shares", 0.5}},
                                              Json{{"symbol", "X"}, {"local_shares", 3}, {"broker_shares", 0}, {"diff_shares", -3}}});
        recon_us["cash"]["adjusted_diff_usd"] = nullptr;  // -> diff_usd
        recon_us["message"] = "m";
        CHECK(notify::format_reconcile_mismatch_html(core::BrokerType::ShioajiLive, "我的帳號", recon_us) ==
              "<b>【🔴 我的帳號】</b>\n<b>[⚠️ 券商 API 定期對帳異常]</b>\nm\n• 庫存 SYM：本機 10 股 vs 券商 10.5 股（差 +0.5）\n"
              "• 庫存 X：本機 3 股 vs 券商 0 股（差 -3）\n• 資金：券商 $1,234,567.50 vs 本機預期 $1,000,000.00（差 +5.00）");
        recon_us["cash"]["status"] = "matched";
        CHECK(notify::format_reconcile_mismatch_html(core::BrokerType::Ibkr, "", recon_us).find("資金") == std::string::npos);
        CHECK(notify::format_reconcile_recovered_html(core::BrokerType::ShioajiTwSim, "", recon_tw) ==
              "<b>【永豐台股模擬】</b>\n<b>[✅ 券商 API 對帳已恢復一致]</b> 庫存與台幣交割戶餘額均已重新核對無誤。");
        CHECK(notify::format_reconcile_recovered_html(core::BrokerType::ShioajiSim, "", Json::object()) ==
              "<b>【永豐美股模擬】</b>\n<b>[✅ 券商 API 對帳已恢復一致]</b> 庫存已重新核對無誤（模擬帳號資金以本機模擬資金池為準，不與券商餘額對帳）。");

        CHECK(notify::format_test_message_html(core::BrokerType::PaperTw, "") ==
              "<b>【台股紙上模擬】</b>\n<b>[GridTrader 測試通知]</b> 你的 GridTrader 寬網格機器人 Telegram 推播已成功連線！");
        // main.py _account_badge_prefix always prepends 🔴 (unlike notifier.py's "not in badge" check)
        CHECK(notify::format_test_message_html(core::BrokerType::ShioajiLive, " 🔴 我的實盤 ").starts_with("<b>【🔴 🔴 我的實盤】</b>\n"));
        CHECK(notify::format_startup_html(core::BrokerType::Paper, "") ==
              "<b>【美股紙上模擬】</b>\n<b>[✅ GridTrader 已啟動]</b> 盯盤與移動停利已恢復運作。");
        CHECK(notify::format_startup_html(core::BrokerType::ShioajiTwLive, "") ==
              "<b>【🔴 永豐台股實盤】</b>\n<b>[✅ GridTrader 已啟動]</b> 盯盤、移動停利與券商對帳已恢復運作。");
    }

    TEST_CASE("HTML escaping of user data (& < > only) incl. the badge and Python's double-escape quirk") {
        const Json ev{{"event", "bot_paused_rejections"}, {"account_id", "paper"}, {"account_label", "<我&的>"},
                      {"bot_name", "<b>A&B</b>"}, {"reason", "x > y \"q\" 'z'"}};
        CHECK(fmt(ev) == "<b>【&lt;我&amp;的&gt;】</b>\n<b>[⚠️ 機器人連續拒單進入冷卻]</b> &lt;b&gt;A&amp;B&lt;/b&gt;：x &gt; y \"q\" 'z'");
        CHECK(notify::esc("a&<>\"'") == "a&amp;&lt;&gt;\"'");
        CHECK(notify::account_badge_prefix(core::BrokerType::Ibkr, "<x>") == "<b>【🟣 &lt;x&gt;】</b>\n");
        const Json untradable{{"event", "quote_untradable_alert"}, {"symbol", "A&B"}, {"held_shares", 10},
                              {"untradable_minutes", 6.9}, {"reason", "r"}};
        CHECK(fmt(untradable) == "<b>[🚨 持股標的盤中報價持續不可交易]</b> A&amp;B（A&amp;amp;B，持倉 10 股，已持續 6 分鐘）\n說明：r");
        const Json staged{{"event", "order_staged"}, {"symbol", "S<"}, {"leg", 2}, {"reason", nullptr}};
        CHECK(fmt(staged) == "<b>[逼近預掛 · 暫佔圈存]</b> S&lt; 2 ");
    }

    TEST_CASE("Python value semantics: float formatting on the exact binary value, int(), str(), truthiness") {
        const auto f2 = [](const Json& v) { return notify::py::fmt_float(&v, 2); };
        CHECK(f2(Json(2.675)) == "2.67");
        CHECK(f2(Json(0.125)) == "0.12");  // exact binary tie -> half-even
        CHECK(f2(Json(0.375)) == "0.38");
        CHECK(f2(Json(-0.004)) == "-0.00");
        CHECK(f2(Json(-0.0)) == "0.00");  // -0.0 is falsy: `or 0`
        CHECK(f2(Json(nullptr)) == "0.00");
        CHECK(f2(Json("12.5")) == "12.50");
        CHECK(f2(Json("abc")) == "0.00");
        CHECK(f2(Json(true)) == "1.00");
        CHECK(f2(Json(7)) == "7.00");
        CHECK(notify::py::fmt_float(nullptr, 2, true, true) == "+0.00");
        const Json big(-1234567.891);
        CHECK(notify::py::fmt_float(&big, 2, true, true) == "-1,234,567.89");
        const Json p4(12.34567);
        CHECK(notify::py::fmt_float(&p4, 4) == "12.3457");
        const Json fi(6.9), neg(-6.9), si(" 42 "), bad("4.2");
        CHECK(notify::py::to_int(&fi) == 6);
        CHECK(notify::py::to_int(&neg) == -6);
        CHECK(notify::py::to_int(&si) == 42);
        CHECK(notify::py::to_int(&bad, 9) == 9);
        const Json fl(12.5), one(1e-05), b(true), lst = Json::array({"a", 1, nullptr});
        CHECK(notify::py::str(&fl) == "12.5");
        CHECK(notify::py::str(&one) == "1e-05");
        CHECK(notify::py::str(&b) == "True");
        CHECK(notify::py::str(nullptr) == "None");
        CHECK(notify::py::str(&lst) == "['a', 1, None]");
        const Json zero(0.0), empty_s(""), empty_a = Json::array();
        CHECK_FALSE(notify::py::truthy(&zero));
        CHECK_FALSE(notify::py::truthy(&empty_s));
        CHECK_FALSE(notify::py::truthy(&empty_a));
        CHECK(notify::py::grouped(-1234567) == "-1,234,567");
        CHECK(notify::py::signed_int(0) == "+0");
        CHECK(notify::py::utf8_prefix("台股abc", 3) == "台股a");
        CHECK(notify::py::utf8_sanitize(std::string("a\xFF") + "b") == "a\xEF\xBF\xBD" "b");
    }

    TEST_CASE("account badges: paper vs SinoPac sim vs live vs IBKR, label injection only when missing") {
        const std::vector<std::pair<core::BrokerType, std::string>> notifier_badges{
            {core::BrokerType::Paper, "<b>【紙上模擬】</b>\n"},          {core::BrokerType::ShioajiSim, "<b>【永豐模擬】</b>\n"},
            {core::BrokerType::ShioajiLive, "<b>【🔴 永豐實盤】</b>\n"},  {core::BrokerType::Ibkr, "<b>【🟣 IBKR】</b>\n"},
            {core::BrokerType::PaperTw, "<b>【台股紙上模擬】</b>\n"},    {core::BrokerType::ShioajiTwSim, "<b>【永豐台股模擬】</b>\n"},
            {core::BrokerType::ShioajiTwLive, "<b>【🔴 永豐台股實盤】</b>\n"}};
        const std::vector<std::pair<core::BrokerType, std::string>> main_badges{
            {core::BrokerType::Paper, "<b>【美股紙上模擬】</b>\n"},        {core::BrokerType::ShioajiSim, "<b>【永豐美股模擬】</b>\n"},
            {core::BrokerType::ShioajiLive, "<b>【🔴 永豐美股實盤】</b>\n"}, {core::BrokerType::Ibkr, "<b>【🟣 IBKR】</b>\n"},
            {core::BrokerType::PaperTw, "<b>【台股紙上模擬】</b>\n"},      {core::BrokerType::ShioajiTwSim, "<b>【永豐台股模擬】</b>\n"},
            {core::BrokerType::ShioajiTwLive, "<b>【🔴 永豐台股實盤】</b>\n"}};
        const Json body{{"event", "bot_auto_recovered"}, {"bot_name", "B"}, {"reason", "R"}};
        for (const auto& [acct, badge] : notifier_badges) {
            CHECK(fmt(with(body, id(acct))) == badge + "<b>[✅ 機器人已自動安全恢復]</b> B：R");
        }
        for (const auto& [acct, badge] : main_badges) {
            CHECK(notify::account_badge_prefix(acct, "") == badge);
            // production path: the account's display label is injected -> live labels gain 🔴, IBKR 🟣
            const auto html = notify::format_event_telegram_html(engine::EngineEvent{"bot_auto_recovered", body}, acct,
                                                                 notify::default_account_label(acct));
            CHECK(html.value() == badge + "<b>[✅ 機器人已自動安全恢復]</b> B：R");
        }
        // existing account id / label in the payload win; a falsy one is replaced
        Json tagged = body;
        tagged["account_id"] = "ibkr";
        tagged["account_label"] = "";
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"x", tagged}, core::BrokerType::Paper, "L").value() ==
              "<b>【🟣 L】</b>\n<b>[✅ 機器人已自動安全恢復]</b> B：R");
        tagged["account_label"] = "🟣 Mine";
        CHECK(notify::format_event_telegram_html(engine::EngineEvent{"x", tagged}, core::BrokerType::Paper, "L").value().starts_with(
            "<b>【🟣 Mine】</b>\n"));
    }

    TEST_CASE("Phase 20 sweep: every template for all 7 accounts, BUY and SELL, speaks its own market and kind") {
        std::size_t total = 0;
        for (const core::BrokerType b : kAllAccounts) {
            const std::string acct = id(b);
            const bool tw = phase20::is_tw_account(acct);
            std::vector<std::string> rendered;
            std::vector<std::string> kinds = kPythonKinds;
            kinds.insert(kinds.end(), kCppKinds.begin(), kCppKinds.end());
            for (const auto& kind : kinds) {
                if (!tw && kTwOnlyEvents.count(kind) != 0) continue;
                if (acct.rfind("shioaji", 0) != 0 && kShioajiOnlyEvents.count(kind) != 0) continue;
                for (const char* action : {"BUY", "SELL"}) {
                    Json neutral = neutral_event(kind, acct, action);
                    neutral["sweep"] = Json{{"cancelled", 1}, {"cancel_pending", 1}, {"failed", 1}};
                    neutral["persisted"] = false;
                    neutral["message"] = "M";
                    const Json minimal{{"event", kind}, {"account_id", acct}, {"action", action}};
                    for (const Json& ev : {neutral_event(kind, acct, action), neutral, minimal}) {
                        if (auto html = notify::format_event_telegram_html(ev)) rendered.push_back(*html);
                    }
                    Json payload = neutral;
                    payload.erase("account_id");
                    const auto injected = notify::format_event_telegram_html(engine::EngineEvent{kind, payload}, b,
                                                                             notify::default_account_label(b));
                    CHECK_MESSAGE(injected.has_value(), kind);
                    if (injected) rendered.push_back(*injected);
                }
            }
            const Json recon{{"message", "m"},
                             {"mismatches", Json::array({Json{{"symbol", "SYM"}, {"local_shares", 1}, {"broker_shares", 2}, {"diff_shares", 1}}})},
                             {"cash", Json{{"supported", true}, {"status", "mismatch"}, {"broker_total_cash_usd", 10.5},
                                           {"local_expected_broker_usd", 9}, {"diff_usd", 1.5}}}};
            for (const std::string_view label : {std::string_view(), notify::default_account_label(b)}) {
                rendered.push_back(notify::format_test_message_html(b, label));
                rendered.push_back(notify::format_startup_html(b, label));
                rendered.push_back(notify::format_reconcile_mismatch_html(b, label, recon));
                rendered.push_back(notify::format_reconcile_recovered_html(b, label, recon));
                rendered.push_back(notify::format_reconcile_recovered_html(b, label, Json::object()));
                rendered.push_back(notify::format_cash_auto_synced_html(b, label, "M"));
            }
            total += rendered.size();
            CHECK(rendered.size() > 200);
            const auto bad = phase20::semantic_violations(rendered, acct);
            CHECK_MESSAGE(bad.empty(), (bad.empty() ? std::string() : bad.front()));
        }
        CHECK(total > 1500);
    }

    TEST_CASE("Phase 20 checker is not vacuous: cross-market and cross-kind texts are flagged") {
        CHECK(phase20::bare_dollar_amount("@ $12.50"));
        CHECK(phase20::bare_dollar_amount("差 $ -3"));
        CHECK_FALSE(phase20::bare_dollar_amount("@ NT$12.50"));
        CHECK_FALSE(phase20::bare_dollar_amount("$ x"));
        CHECK(phase20::code_hit("買 2330 股", "2330"));
        CHECK_FALSE(phase20::code_hit("編號 123300", "2330"));
        CHECK(phase20::word_hit("RTH only", "RTH"));
        CHECK_FALSE(phase20::word_hit("NORTH", "RTH"));
        // a TW queued-order push shown on a US account / a US one on a TW account
        const std::string tw_html = fmt(neutral_event("compensation_queued", "paper_tw", "BUY"));
        const std::string us_html = fmt(neutral_event("order_filled", "paper", "BUY"));
        CHECK_FALSE(phase20::semantic_violations({tw_html}, "paper").empty());
        CHECK_FALSE(phase20::semantic_violations({us_html}, "paper_tw").empty());
        CHECK_FALSE(phase20::semantic_violations({"T+1 交割"}, "shioaji_tw_sim").empty());
        // kind rules: a broker claim on paper, SinoPac on IBKR, paper money on live
        CHECK_FALSE(phase20::semantic_violations({fmt(neutral_event("order_submitted", "shioaji_sim", "BUY"))}, "paper").empty());
        CHECK_FALSE(phase20::semantic_violations({fmt(neutral_event("cancel_failed_alert", "shioaji_live", "BUY"))}, "ibkr").empty());
        CHECK_FALSE(phase20::semantic_violations({"<b>【紙上模擬】</b>"}, "shioaji_live").empty());
        // and the real renders are clean
        CHECK(phase20::semantic_violations({tw_html}, "paper_tw").empty());
        CHECK(phase20::semantic_violations({us_html}, "paper").empty());
    }
}
