// GridTrader route C - custom-ETF constituent tables as the feeds secondary fallback catalog (etf_fallback_hook.hpp).
#include "engine/etf/etf_fallback_hook.hpp"

#include "engine/etf/etf_themes.hpp"
#include "market/feeds/market_data_provider.hpp"

#include <optional>
#include <string_view>

namespace gt::engine::etf {

void install_etf_fallback_catalog() {
    feeds::set_secondary_fallback_catalog([](core::Market market, std::string_view sym) -> std::optional<feeds::FallbackPrices> {
        std::optional<FallbackQuote> q;
        switch (market) {
            case core::Market::TW:
                // etf::fallback_quote(TW) also falls back to the US table; Python's TW branch never does.  The two
                // tables are disjoint (numeric TW codes vs US tickers; asserted by tools/parity/gen_golden_synth.py).
                if (!us_fallback_quote(sym)) q = fallback_quote(core::Market::TW, sym);
                break;
            case core::Market::US:
                q = us_fallback_quote(sym);
                break;
        }
        if (!q) return std::nullopt;
        return feeds::FallbackPrices{q->price, q->high_52w, q->low_52w};
    });
}

}  // namespace gt::engine::etf
