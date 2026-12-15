// GridTrader route C - US prefunded (H-account T+1) settlement netting shared by cash gate, cash sync, and withdrawable.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>

namespace gt::engine {

// V-P1-02 + P1-01 (D01): US T+1 sell settlement union separating T-1 sells (settling today) from T+0 sells (settling tomorrow).
struct UsSellSettlement {
    Money unposted_sell_credit;
    Money total_unsettled_sell;
    Money effective_receivable;   // future (> today_ny) + unkeyed broker receivable (excludes expired/settled today)
    Money t0_broker_receivable;   // pre-open today_ny (or unkeyed non-future) broker receivable subject to BP headroom cap
    Money t0_sell;
    Money future_sell;
    bool unkeyed_fallback{false};
};
UsSellSettlement us_sell_settlement(EngineContext& ctx, const broker::BrokerAccountBalance& bal);

// US T+1 prefunded BUY settlement union separating T-1 buys (settling today) from T+0 buys (settling tomorrow).
struct UsBuySettlement {
    Money t0_buy;
    Money future_buy;
    Money future_broker_payable;  // d > today_ny confirmed broker payable (guaranteed unapplied to raw_tot)
    Money future_local_unposted;  // d > today_ny local buys not yet covered by future_broker_payable
    Money effective_payable;
    Money unposted_future_buy;
    bool keyed{false};
};
UsBuySettlement us_buy_settlement(EngineContext& ctx, const broker::BrokerAccountBalance& bal);

struct PrefundedSettlementInputs {
    Money payable;
    Money future_payable;
    Money future_local_buy;
    Money receivable;
    Money t0_receivable;
    Money recent_buy_fills;
    std::optional<Money> unposted_sell;
    std::optional<UsSellSettlement> us_sell;
};
PrefundedSettlementInputs prefunded_settlement_inputs(EngineContext& ctx, const broker::BrokerAccountBalance& bal);

// D01-P1-01 + P1-01/P1-02: unified prefunded US H-account net settlement calculation shared by cash gate, cash sync, and withdrawable.
struct PrefundedBalanceNet {
    Money unapplied_broker_payable;
    Money local_unposted_buy;
    Money effective_payable;
    Money effective_receivable;
    Money effective_broker_total;
    Money settled_total;
};
PrefundedBalanceNet compute_prefunded_balance_net(Money raw_tot, Money raw_avail, Money broker_open_res, Money payable,
                                                  Money receivable, Money unposted_sell_credit, Money recent_buy_fills,
                                                  Money bp_earmark_headroom = Money{},
                                                  Money stale_expired_bp = Money{},
                                                  Money t0_receivable = Money{},
                                                  Money future_payable = Money{},
                                                  Money future_local_buy = Money{});

}  // namespace gt::engine
