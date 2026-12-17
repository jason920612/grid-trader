// GridTrader route C - the 7-account broker factory (strategy_engine broker construction) with strict isolation:
//
//   paper / paper_tw            PaperBroker over the PAPER market data (overrides allowed)
//   shioaji_sim / shioaji_tw_sim   Shioaji US / TW brokers on the SIM-tier sidecar process
//   shioaji_live / shioaji_tw_live Shioaji US / TW brokers on the LIVE-tier sidecar process - a DIFFERENT OS process
//                               (own supervisor, own token, own socket); the live tier always runs sidecar.py
//                               (never the fake, never extra arguments) and accepts only the SDK named "shioaji"
//   ibkr                        IbkrStubBroker over the LIVE market data
// Live market data never accepts price overrides; on the live US one a Yahoo print older than 60 s is stale (M5-Fix
// P1-E: the adapters' fallback is never a fresh trigger price).  US + TW brokers of one tier share that tier's sidecar and,
// for one API key, one sidecar session (SessionPool).  Sidecars start lazily on the first Shioaji broker; a tier's
// supervisor is created once and shared (shared_ptr) with its brokers - never replaced, even mid-restart (P1-1).
#pragma once

#include "broker/ibroker.hpp"
#include "broker/shioaji_common.hpp"
#include "market/fees_tw.hpp"

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace gt::broker {

struct BrokerFactoryConfig {
    std::filesystem::path python;
    std::filesystem::path sidecar_script;       // broker_sidecar/sidecar.py (both tiers by default)
    ShioajiTransportKind shioaji_transport{ShioajiTransportKind::Python};
    std::filesystem::path shioaji_bin;          // official standalone Rust shioaji binary (Http transport)
    std::filesystem::path sim_script_override;  // tests: fake_sidecar.py for the SIM tier only
    std::vector<std::string> sim_extra_args;
    std::filesystem::path runtime_dir;
    std::filesystem::path log_dir;
    bool watchdog = true;
    int ping_interval_ms = 5'000;
    market::TwFeeParams tw_fees;
    core::Ratio us_fee_rate_pct = core::Ratio::from_raw(8'000'000);  // 0.08 %
    // M4-C2 `gridtrader_cpp --offline`: every MarketDataProvider runs with enable_live = false (static catalog quotes,
    // deterministic synthetic K-bars, no Yahoo / TWSE network) - parity runs and API tests.
    bool offline_market_data = false;
    // M5 `--eval-mode event`: paper brokers also price from a fresh trade on the shared QuoteBoard (PaperOptions::board);
    // false (poll10s) keeps the Python-parity market-data-only paper quotes.
    bool paper_quote_board = false;
    // Optional UI-push hooks forwarded into ShioajiDeps (live/sim quote, book, and trade streams).
    LiveQuoteCallback on_live_quote{};
    LiveBookCallback on_live_book{};
    LiveTradeCallback on_live_trade{};
};

class BrokerFactory {
public:
    BrokerFactory(BrokerFactoryConfig config, const core::IClock& clock, const market::TwseCalendarRegistry& calendar,
                  feeds::IHttpClient& http, market::QuoteBoard& board, storage::KbarStore* history = nullptr);
    ~BrokerFactory();
    BrokerFactory(const BrokerFactory&) = delete;
    BrokerFactory& operator=(const BrokerFactory&) = delete;

    // Creates the account's broker on first use (credentials required for the 4 Shioaji accounts).  M4 P1-3: a
    // Shioaji account asked again with DIFFERENT credentials (API key, secret, CA path, CA password, person id) gets
    // a NEW adapter (the old one stays alive for whoever still holds it - AccountManager::reload_broker disconnects
    // it); identical credentials return the cached adapter.
    tl::expected<IBroker*, std::string> broker(core::BrokerType type, const std::optional<ShioajiCredentials>& creds = {});
    tl::expected<std::shared_ptr<IBroker>, std::string> shared_broker(core::BrokerType type,
                                                                      const std::optional<ShioajiCredentials>& creds = {});
    // Read-only lookup of an already-constructed broker adapter (never starts a sidecar or touches credentials).
    [[nodiscard]] std::shared_ptr<IBroker> existing_broker(core::BrokerType type) const;
    // sha256 over every credential field (length-prefixed) - never the secrets themselves; "" without credentials.
    [[nodiscard]] static std::string credentials_fingerprint(const std::optional<ShioajiCredentials>& creds);
    // V-13: idempotently tear down all brokers (stopping async threads + disconnecting) and all transports.
    void shutdown();
    [[nodiscard]] std::shared_ptr<SidecarSupervisor> supervisor(SidecarTier tier) const;
    [[nodiscard]] std::shared_ptr<IShioajiTransport> transport(SidecarTier tier) const;
    static SidecarTier tier_of(core::BrokerType type) noexcept;  // live accounts -> Live, else Sim
    feeds::MarketDataProvider& market_data(bool paper, core::Market market);
    // D05-P1-2: dedicated MarketDataProvider & QuoteBoard for SidecarTier::Sim so simulation ticks/snapshots never
    // touch Live quote caches or advance Live QuoteBoard timestamps.
    feeds::MarketDataProvider& sim_market_data(core::Market market);
    [[nodiscard]] market::QuoteBoard& sim_quote_board() noexcept { return sim_board_; }
    SessionPool& session_pool(SidecarTier tier);

private:
    tl::expected<std::shared_ptr<IShioajiTransport>, std::string> ensure_transport(SidecarTier tier);

    BrokerFactoryConfig cfg_;
    const core::IClock& clock_;
    const market::TwseCalendarRegistry& calendar_;
    feeds::IHttpClient& http_;
    market::QuoteBoard& board_;
    market::QuoteBoard sim_board_;  // D05-P1-2: isolated tape for ShioajiSim / ShioajiTwSim
    storage::KbarStore* history_;
    mutable std::mutex mutex_;
    std::array<std::unique_ptr<feeds::MarketDataProvider>, 6> md_;  // [paper US/TW, live US/TW, sim US/TW]
    std::array<std::shared_ptr<IShioajiTransport>, 2> sidecars_;     // [live, sim]; shared with the brokers (P1-1)
    std::array<SessionPool, 2> pools_;
    struct Built {
        std::shared_ptr<IBroker> broker;
        std::string creds_fingerprint;  // M4 P1-3: what it was built with
    };
    std::map<core::BrokerType, Built> brokers_;
};

}  // namespace gt::broker
