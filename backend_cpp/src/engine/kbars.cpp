// GridTrader route C - M4-B K-bar retrieval (see kbars.hpp).
#include "engine/kbars.hpp"

#include "core/text.hpp"

#include <algorithm>

namespace gt::engine {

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

KbarsPayload load_symbol_kbars(EngineContext& ctx, feeds::MarketDataProvider* md, storage::KbarStore* store, const std::string& symbol,
                               int days) {
    KbarsPayload out;
    out.symbol = core::text::ascii_upper(core::text::py_strip(symbol));
    const int n = std::clamp(days, 1, 10'000);
    const bool paper = ctx.profile().paper;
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
            auto r = ctx.broker().get_kbars_with_source(out.symbol, n, paper, false, check_date);
            raw = std::move(r.bars);
            out.data_source = std::string(feeds::to_string(r.source));
        } catch (const std::exception&) {
            out.data_source = "unavailable";
        }
        out.history_source = out.data_source;
    }
    if (raw.empty() && store != nullptr) {
        // every source failed: the persisted long-range series is still served (never a synthetic one on live)
        if (auto series = store->load(std::string(core::to_string(ctx.market())), out.symbol); series && !series->bars.empty()) {
            raw = series->bars;
            out.data_source = "cache";
            out.history_source = series->meta.source;
            out.cache_hit = true;
        }
    }
    try {
        out.quote = ctx.broker().get_browse_quote(out.symbol);
    } catch (const std::exception&) {
        if (md != nullptr) out.quote = md->cached_or_fallback_quote(out.symbol);
    }
    if (raw.empty()) {
        out.data_source = "unavailable";
        return out;
    }
    auto stitched = feeds::stitch_live_quote_into_kbars(raw, out.quote ? &*out.quote : nullptr, ctx.session(), ctx.now_ms());
    if (stitched.size() > static_cast<std::size_t>(n)) stitched.erase(stitched.begin(), stitched.end() - n);
    out.bars = std::move(stitched);
    if (out.quote && !out.quote->is_stale && !out.bars.empty()) {
        const auto src = out.quote->source;
        const bool live_src = src == feeds::QuoteSource::ShioajiUs || src == feeds::QuoteSource::ShioajiTw || src == feeds::QuoteSource::Yahoo ||
                              src == feeds::QuoteSource::TwseMis || src == feeds::QuoteSource::SimulatedTick;
        out.live_stitched = live_src && out.bars.back().close == feeds::r2(out.quote->price);
    }
    return out;
}

}  // namespace gt::engine
