// GridTrader route C - US halt book tracking Market / Exchange / Symbol halts independently.
//
// Fixes overlapping exchange halts (e.g. NASDAQ + NYSE halted simultaneously: resuming NASDAQ must NEVER unhalt
// NYSE), fails closed for symbols with unknown exchange while any exchange halt is active, and gates updates by
// monotonic sequence number so an older out-of-order resume event can never clear a newer halt.
#pragma once

#include "core/text.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace gt::broker {

class UsHaltBook {
public:
    void clear() {
        market_halted_ = false;
        market_seq_ = -1;
        halted_exchanges_.clear();
        exchange_seq_.clear();
        halted_symbols_.clear();
        symbol_seq_.clear();
    }

    void clear_all() {
        clear();
        symbol_exchange_.clear();
    }

    void copy_exchanges_to(UsHaltBook& dst) const { dst.symbol_exchange_ = symbol_exchange_; }

    [[nodiscard]] bool has_any_halt() const noexcept {
        return market_halted_ || !halted_exchanges_.empty() || !halted_symbols_.empty();
    }

    void note_symbol_exchange(std::string_view symbol, std::string_view exchange) {
        const std::string sym = norm(symbol);
        const std::string ex = norm(exchange);
        if (!sym.empty() && !ex.empty()) symbol_exchange_[sym] = ex;
    }

    // A replay of an already processed resume must not lift a subsequent quote-derived halt.
    [[nodiscard]] bool resume_seen(std::string_view scope, std::string_view exchange, std::string_view symbol,
                                   std::int64_t seq) const {
        if (scope == "market") return seq <= market_seq_;
        const auto& sequences = scope == "exchange" ? exchange_seq_ : symbol_seq_;
        const auto it = sequences.find(norm(scope == "exchange" ? exchange : symbol));
        return it != sequences.end() && seq <= it->second;
    }

    // Applies one halt / resume event.  Returns true when broad market/exchange state changed
    // (caller should re-evaluate all cached US symbols).  Out-of-order older seq is ignored.
    bool apply_event(std::string_view scope_raw, std::string_view exchange_raw, std::string_view symbol_raw,
                     bool is_halted, std::optional<std::int64_t> seq = std::nullopt) {
        const std::string scope = core::text::ascii_lower(core::text::py_strip(scope_raw));
        const std::string ex = norm(exchange_raw);
        const std::string sym = norm(symbol_raw);
        if (!sym.empty() && !ex.empty()) symbol_exchange_[sym] = ex;

        if (scope == "market") {
            if (seq && *seq < market_seq_) return false;
            if (seq) market_seq_ = *seq;
            market_halted_ = is_halted;
            return true;
        }
        if (scope == "exchange") {
            if (ex.empty()) {
                if (seq && *seq < market_seq_) return false;
                if (seq) market_seq_ = *seq;
                market_halted_ = is_halted;
                return true;
            }
            if (seq) {
                const auto it = exchange_seq_.find(ex);
                if (it != exchange_seq_.end() && *seq < it->second) return false;
                exchange_seq_[ex] = *seq;
            }
            if (is_halted) halted_exchanges_.insert(ex);
            else halted_exchanges_.erase(ex);
            return true;
        }
        if (scope == "symbol") {
            if (sym.empty()) return false;
            if (seq) {
                const auto it = symbol_seq_.find(sym);
                if (it != symbol_seq_.end() && *seq < it->second) return false;
                symbol_seq_[sym] = *seq;
            }
            if (is_halted) halted_symbols_.insert(sym);
            else halted_symbols_.erase(sym);
            return false;
        }
        // Unknown scope: fail closed if halting, ignore ambiguous resume.
        if (is_halted) {
            if (!sym.empty()) {
                halted_symbols_.insert(sym);
                return false;
            }
            market_halted_ = true;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool is_halted(std::string_view symbol_raw) const {
        return is_halted_with_exchange(symbol_raw, {});
    }

    [[nodiscard]] bool is_halted_with_exchange(std::string_view symbol_raw, std::string_view exchange_raw) const {
        if (market_halted_) return true;
        const std::string sym = norm(symbol_raw);
        if (!sym.empty() && halted_symbols_.count(sym) != 0) return true;
        if (!halted_exchanges_.empty()) {
            const std::string ex = norm(exchange_raw);
            if (!ex.empty()) return halted_exchanges_.count(ex) != 0;
            const auto it = symbol_exchange_.find(sym);
            if (it == symbol_exchange_.end()) return true;  // fail closed when exchange unknown
            if (halted_exchanges_.count(it->second) != 0) return true;
        }
        return false;
    }

    [[nodiscard]] bool any_broad_halt() const noexcept { return market_halted_ || !halted_exchanges_.empty(); }
    [[nodiscard]] bool market_halted() const noexcept { return market_halted_; }
    [[nodiscard]] const auto& halted_symbols() const noexcept { return halted_symbols_; }
    [[nodiscard]] const auto& halted_exchanges() const noexcept { return halted_exchanges_; }
    [[nodiscard]] std::string exchange_for(std::string_view symbol) const {
        const auto it = symbol_exchange_.find(norm(symbol));
        return it == symbol_exchange_.end() ? std::string{} : it->second;
    }

private:
    static std::string norm(std::string_view s) { return core::text::ascii_upper(core::text::py_strip(s)); }

    bool market_halted_{false};
    std::int64_t market_seq_{-1};
    std::set<std::string> halted_exchanges_;
    std::map<std::string, std::int64_t> exchange_seq_;
    std::set<std::string> halted_symbols_;
    std::map<std::string, std::int64_t> symbol_seq_;
    std::map<std::string, std::string> symbol_exchange_;
};

}  // namespace gt::broker
