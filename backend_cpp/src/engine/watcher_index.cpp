// GridTrader route C - M5 per-account watcher index (see watcher_index.hpp).
#include "engine/watcher_index.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/engine_context.hpp"
#include "engine/position_protections.hpp"

#include <algorithm>

namespace gt::engine {

std::uint8_t WatcherSet::reasons(const std::string& symbol) const noexcept {
    const auto it = symbols.find(symbol);
    return it == symbols.end() ? std::uint8_t{0} : it->second;
}

const std::vector<std::string>* WatcherSet::bots_of(const std::string& symbol) const noexcept {
    const auto it = bots_by_symbol.find(symbol);
    return it == bots_by_symbol.end() ? nullptr : &it->second;
}

#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
void WatcherCell::publish(std::shared_ptr<const WatcherSet> w) noexcept { ptr_.store(std::move(w), std::memory_order_release); }
std::shared_ptr<const WatcherSet> WatcherCell::load() const noexcept { return ptr_.load(std::memory_order_acquire); }
#else
void WatcherCell::publish(std::shared_ptr<const WatcherSet> w) noexcept {
    while (guard_.test_and_set(std::memory_order_acquire)) {
    }
    ptr_.swap(w);
    guard_.clear(std::memory_order_release);
    // the previous set (now in `w`) is released outside the guard
}
std::shared_ptr<const WatcherSet> WatcherCell::load() const noexcept {
    while (guard_.test_and_set(std::memory_order_acquire)) {
    }
    std::shared_ptr<const WatcherSet> copy = ptr_;
    guard_.clear(std::memory_order_release);
    return copy;
}
#endif

std::string normalize_watch_symbol(core::Market market, std::string_view symbol) {
    std::string out(core::text::py_strip(core::text::ascii_upper(core::text::py_strip(symbol))));
    if (market == core::Market::TW) {
        for (const std::string_view suffix : {std::string_view(".TWO"), std::string_view(".TW")}) {
            if (out.size() > suffix.size() && out.compare(out.size() - suffix.size(), suffix.size(), suffix) == 0) {
                out.resize(out.size() - suffix.size());
                break;
            }
        }
    }
    return out;
}

bool symbol_shape_matches(core::Market market, std::string_view symbol, core::OrderLot lot) noexcept {
    if (symbol.empty()) return false;
    const bool digit_first = symbol.front() >= '0' && symbol.front() <= '9';
    switch (market) {
        case core::Market::TW: return digit_first;
        case core::Market::US: return lot == core::OrderLot::Common && !digit_first;
    }
    return false;
}

std::shared_ptr<const WatcherSet> build_watcher_set(EngineContext& ctx) {
    auto w = std::make_shared<WatcherSet>();
    w->market = ctx.market();
    w->built_at_mutations = ctx.mutations();
    const auto add = [&w](const std::string& sym, std::uint8_t why, const std::string* bot_id) {
        if (sym.empty()) return;
        auto& bits = w->symbols[sym];
        bits = static_cast<std::uint8_t>(bits | why);
        if (bot_id == nullptr) return;
        auto& ids = w->bots_by_symbol[sym];
        if (std::find(ids.begin(), ids.end(), *bot_id) == ids.end()) ids.push_back(*bot_id);
    };
    const auto watchable = [](const storage::BotConfig& b) {
        return !bot_paused(b) || is_exit_only_cooldown(b) || is_classic_grid_wait_edit_exit_eligible(b);
    };
    const std::vector<storage::BotConfig> bots = ctx.db().list_bots_safe().valid;
    w->total_bots = bots.size();
    // custom ETF id -> constituent symbols (read only when a watchable custom-ETF bot exists)
    std::unordered_map<std::string, std::vector<std::string>> etf_members;
    if (std::any_of(bots.begin(), bots.end(), [&](const storage::BotConfig& b) { return b.custom_etf_id && watchable(b); })) {
        for (const auto& etf : ctx.db().list_custom_etfs_safe().valid) {
            auto& members = etf_members[etf.id];
            for (const auto& c : etf.constituents) members.push_back(c.symbol);
        }
    }
    for (const auto& b : bots) {
        if (!watchable(b)) continue;
        if (b.custom_etf_id) {
            // a basket bot wakes on ANY constituent: its own legs and the linked ETF's current members
            for (const auto& c : b.etf_constituents) add(normalize_watch_symbol(w->market, c.symbol), kWatchEtfBot, &b.id);
            if (const auto it = etf_members.find(*b.custom_etf_id); it != etf_members.end()) {
                for (const auto& s : it->second) add(normalize_watch_symbol(w->market, s), kWatchEtfBot, &b.id);
            }
            continue;
        }
        add(normalize_watch_symbol(w->market, b.symbol), kWatchBot, &b.id);
    }
    // every ACTIVE row (queued / processing / resting_limit), never the finished history (limit 0)
    for (const auto& c : ctx.db().list_compensation_orders_safe(std::nullopt, 0).valid) {
        if (c.status == core::CompStatus::Queued) ++w->queued_comps;
        if (c.status != core::CompStatus::Queued && c.status != core::CompStatus::RestingLimit) continue;
        if (c.custom_etf_id || c.source == storage::CompSource::CustomEtf) continue;  // ETF baskets: the poll cycle
        add(normalize_watch_symbol(w->market, c.symbol), kWatchComp, nullptr);
    }
    for (const auto& sym : active_protection_symbols(ctx)) {
        const auto pos = ctx.db().get_manual_position(sym);
        if (!pos || !pos->shares.is_positive()) continue;
        ++w->active_protections;
        add(normalize_watch_symbol(w->market, sym), kWatchPositionProtection, nullptr);
    }
    return w;
}

std::shared_ptr<const WatcherSet> refresh_watchers(EngineContext& ctx) {
    auto w = build_watcher_set(ctx);
    ctx.watchers().publish(w);
    return w;
}

std::shared_ptr<const WatcherSet> current_watchers(EngineContext& ctx) {
    auto w = ctx.watchers().load();
    if (w && w->built_at_mutations == ctx.mutations()) return w;
    return refresh_watchers(ctx);
}

}  // namespace gt::engine
