// GridTrader route C - M4-B K-bar retrieval (see kbars.hpp).
#include "engine/kbars.hpp"

#include "core/text.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

std::optional<std::string> range_start(const std::string& rk, core::CivilDate today) {
    if (rk == "max") return std::nullopt;
    int months = 0;
    int years = 0;
    if (rk == "1m") months = 1;
    else if (rk == "3m") months = 3;
    else if (rk == "6m") months = 6;
    else if (rk == "1y") years = 1;
    else if (rk == "3y") years = 3;
    else if (rk == "5y") years = 5;
    else years = 10;
    core::CivilDate d = today;
    if (months > 0) {
        int m = today.month - months;
        int y = today.year;
        while (m <= 0) {
            m += 12;
            --y;
        }
        d.year = y;
        d.month = m;
        d.day = std::min(today.day, 28);
    } else {
        d.year = today.year - years;
        if (!core::is_valid(d)) d.day = 28;
    }
    return core::to_iso(d);
}

}  // namespace

Json KbarsPayload::to_json() const {
    Json j = Json::object();
    j["symbol"] = symbol;
    Json b = Json::array();
    for (const auto& k : bars) {
        Json r = Json::object();
        r["time"] = k.time;
        r["open"] = px_json(k.open);
        r["high"] = px_json(k.high);
        r["low"] = px_json(k.low);
        r["close"] = px_json(k.close);
        r["volume"] = k.volume;
        b.push_back(std::move(r));
    }
    j["bars"] = std::move(b);
    j["data_source"] = data_source;
    Json h = Json::object();
    h["history_source"] = history_source.empty() ? data_source : history_source;
    h["cache_hit"] = cache_hit;
    h["start_date"] = bars.empty() ? Json() : Json(bars.front().time);
    h["end_date"] = bars.empty() ? Json() : Json(bars.back().time);
    h["bar_count"] = bars.size();
    h["live_source"] = quote ? std::string(feeds::to_string(quote->source)) : std::string();
    h["live_stitched"] = live_stitched;
    j["history"] = std::move(h);
    return j;
}

KbarsPayload load_symbol_kbars(broker::IBroker& broker, core::Market market, bool paper,
                               const market::MarketSessionInfo& session, std::int64_t now_ms,
                               feeds::MarketDataProvider* md, storage::KbarStore* store,
                               const std::string& symbol, int days, const std::optional<std::string>& range_key) {
    KbarsPayload out;
    out.symbol = core::text::ascii_upper(core::text::py_strip(symbol));
    std::optional<std::string> start;
    int req_days = days;
    if (range_key) {
        const auto z = market == core::Market::TW ? core::to_taipei(now_ms) : core::to_new_york(now_ms);
        start = range_start(*range_key, z.local.date);
        const bool use_long = !start || *start < core::to_iso(core::add_days(z.local.date, -600));
        req_days = use_long ? 10'000 : 450;
    }
    const int n = std::clamp(req_days, 1, 10'000);
    const std::string check_date = md != nullptr ? md->effective_market_date() : std::string();
    std::vector<storage::KBar> raw;
    if (n > 450 && md != nullptr) {
        auto h = md->get_history_kbars_with_source(out.symbol, std::nullopt, static_cast<std::size_t>(n), check_date);
        raw = std::move(h.bars);
        out.data_source = h.source;
        out.history_source = h.history_source;
        out.cache_hit = h.cache_hit;
    } else {
        try {
            auto r = broker.get_kbars_with_source(out.symbol, n, paper, false, check_date);
            raw = std::move(r.bars);
            out.data_source = std::string(feeds::to_string(r.source));
        } catch (const std::exception&) {
            out.data_source = "unavailable";
        }
        out.history_source = out.data_source;
    }
    if (raw.empty() && store != nullptr) {
        // every source failed: the persisted long-range series is still served (never a synthetic one on live)
        if (auto series = store->load(std::string(core::to_string(market)), out.symbol); series && !series->bars.empty()) {
            raw = series->bars;
            out.data_source = "cache";
            out.history_source = series->meta.source;
            out.cache_hit = true;
        }
    }
    try {
        out.quote = broker.get_browse_quote(out.symbol);
    } catch (const std::exception&) {
        if (md != nullptr) out.quote = md->cached_or_fallback_quote(out.symbol);
    }
    if (raw.empty()) {
        out.data_source = "unavailable";
        return out;
    }
    auto stitched = feeds::stitch_live_quote_into_kbars(raw, out.quote ? &*out.quote : nullptr, session, now_ms);
    if (stitched.size() > static_cast<std::size_t>(n)) stitched.erase(stitched.begin(), stitched.end() - n);
    if (start && !stitched.empty()) {
        std::vector<storage::KBar> sliced;
        for (const auto& b : stitched) {
            if (b.time >= *start) sliced.push_back(b);
        }
        if (sliced.size() >= 2) stitched = std::move(sliced);
        else if (stitched.size() > 2) stitched.erase(stitched.begin(), stitched.end() - 2);
    }
    out.bars = std::move(stitched);
    if (out.quote && !out.quote->is_stale && !out.bars.empty()) {
        const auto src = out.quote->source;
        const bool live_src = src == feeds::QuoteSource::ShioajiUs || src == feeds::QuoteSource::ShioajiTw || src == feeds::QuoteSource::Yahoo ||
                              src == feeds::QuoteSource::TwseMis || src == feeds::QuoteSource::SimulatedTick;
        out.live_stitched = live_src && out.bars.back().close == feeds::r2(out.quote->price);
    }
    return out;
}

KbarsPayload load_symbol_kbars(EngineContext& ctx, feeds::MarketDataProvider* md, storage::KbarStore* store,
                               const std::string& symbol, int days, const std::optional<std::string>& range_key) {
    return load_symbol_kbars(ctx.broker(), ctx.market(), ctx.profile().paper, ctx.session(), ctx.now_ms(), md, store,
                             symbol, days, range_key);
}

}  // namespace gt::engine
