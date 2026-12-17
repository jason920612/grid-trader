// GridTrader route C - 7-account broker factory (see broker_factory.hpp).
#include "broker/broker_factory.hpp"

#include "broker/ibkr_stub.hpp"
#include "broker/native/native_transport.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "broker/paper_broker.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

namespace gt::broker {

BrokerFactory::BrokerFactory(BrokerFactoryConfig config, const core::IClock& clock,
                             const market::TwseCalendarRegistry& calendar, feeds::IHttpClient& http,
                             market::QuoteBoard& board, storage::KbarStore* history)
    : cfg_(std::move(config)), clock_(clock), calendar_(calendar), http_(http), board_(board), history_(history) {}

BrokerFactory::~BrokerFactory() { shutdown(); }

void BrokerFactory::shutdown() {
    std::map<core::BrokerType, Built> old_brokers;
    std::array<std::shared_ptr<IShioajiTransport>, 2> old_sidecars;
    std::vector<feeds::MarketDataProvider*> mds;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        old_brokers.swap(brokers_);
        old_sidecars.swap(sidecars_);
        for (const auto& slot : md_) {
            if (slot) mds.push_back(slot.get());
        }
    }
    old_brokers.clear();  // brokers stop async threads and log out before their sidecars stop
    for (auto& s : old_sidecars) {
        if (s) s->stop();
    }
    for (feeds::MarketDataProvider* m : mds) m->stop_background_tasks();
}

SidecarTier BrokerFactory::tier_of(core::BrokerType type) noexcept {
    switch (type) {
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::ShioajiTwLive:
            return SidecarTier::Live;
        case core::BrokerType::Paper:
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::Ibkr:
        case core::BrokerType::PaperTw:
        case core::BrokerType::ShioajiTwSim:
            return SidecarTier::Sim;
    }
    return SidecarTier::Sim;
}

feeds::MarketDataProvider& BrokerFactory::market_data(bool paper, core::Market market) {
    const std::size_t idx = (paper ? 0U : 2U) + (market == core::Market::TW ? 1U : 0U);
    auto& slot = md_[idx];
    if (!slot) {
        feeds::MdpOptions o;
        o.market = market;
        o.allow_overrides = paper;  // live market data never takes slider prices
        o.enable_live = !cfg_.offline_market_data;
        o.async_split_sync = true;
        slot = std::make_unique<feeds::MarketDataProvider>(o, http_, clock_, calendar_, history_, paper ? nullptr : &board_);
        // M5-Fix P1-E: the live US market data is the Shioaji US / IBKR adapters' fallback when quote.snapshots fails -
        // a Yahoo print older than 60 s (the US broker-snapshot freshness rule) is stale there.  Paper market data keeps
        // the Python semantics (REST parity); TW keeps its 15 min Yahoo rule (quote_tradable P2-4).
        if (!paper && market == core::Market::US) slot->yahoo().set_print_stale_after_ms(kUsSnapshotFreshMs);
    }
    return *slot;
}

feeds::MarketDataProvider& BrokerFactory::sim_market_data(core::Market market) {
    const std::size_t idx = 4U + (market == core::Market::TW ? 1U : 0U);
    auto& slot = md_[idx];
    if (!slot) {
        feeds::MdpOptions o;
        o.market = market;
        o.allow_overrides = false;
        o.enable_live = !cfg_.offline_market_data;
        o.async_split_sync = true;
        slot = std::make_unique<feeds::MarketDataProvider>(o, http_, clock_, calendar_, history_, &sim_board_);
        if (market == core::Market::US) slot->yahoo().set_print_stale_after_ms(kUsSnapshotFreshMs);
    }
    return *slot;
}

SessionPool& BrokerFactory::session_pool(SidecarTier tier) { return pools_[tier == SidecarTier::Live ? 0 : 1]; }

std::shared_ptr<SidecarSupervisor> BrokerFactory::supervisor(SidecarTier tier) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return std::dynamic_pointer_cast<SidecarSupervisor>(sidecars_[tier == SidecarTier::Live ? 0 : 1]);
}

std::shared_ptr<IShioajiTransport> BrokerFactory::transport(SidecarTier tier) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return sidecars_[tier == SidecarTier::Live ? 0 : 1];
}

tl::expected<std::shared_ptr<IShioajiTransport>, std::string> BrokerFactory::ensure_transport(SidecarTier tier) {
    auto& slot = sidecars_[tier == SidecarTier::Live ? 0 : 1];
    // P1-1: an existing transport is NEVER stopped or replaced - not even mid-restart (ready() == false): brokers
    // of this tier hold it, and its own watchdog brings the process back.  Only a tier without one gets a new one.
    if (slot) return slot;
    if (cfg_.shioaji_transport == ShioajiTransportKind::Http) {
        native::NativeTransportOptions no;
        no.tier = tier;
        no.shioaji_bin = cfg_.shioaji_bin;
        if (no.shioaji_bin.empty() && !cfg_.python.empty()) {
#if defined(_WIN32)
            no.shioaji_bin = cfg_.python.parent_path() / "shioaji.exe";
#else
            no.shioaji_bin = cfg_.python.parent_path() / "shioaji";
#endif
        }
        no.runtime_dir = cfg_.runtime_dir;
        no.log_dir = cfg_.log_dir;
        no.watchdog = cfg_.watchdog;
        no.ping_interval_ms = cfg_.ping_interval_ms;
        std::shared_ptr<IShioajiTransport> made = std::make_shared<native::NativeShioajiTransport>(std::move(no), clock_);
        auto hello = made->start();
        if (!hello) {
            made->stop();
            return tl::unexpected(core::text::sanitize_utf8(hello.error()));
        }
        slot = made;
        return slot;
    }
    SupervisorOptions o;
    o.process.tier = tier;
    o.process.python = cfg_.python;
    o.process.script = (tier == SidecarTier::Sim && !cfg_.sim_script_override.empty()) ? cfg_.sim_script_override
                                                                                       : cfg_.sidecar_script;
    if (tier == SidecarTier::Sim) o.process.extra_args = cfg_.sim_extra_args;  // never forwarded to the live tier
    o.process.runtime_dir = cfg_.runtime_dir;
    if (!cfg_.log_dir.empty()) {
        o.process.log_path = cfg_.log_dir / (std::string("sidecar_") + std::string(to_string(tier)) + ".log");
    }
    o.watchdog = cfg_.watchdog;
    o.ping_interval_ms = cfg_.ping_interval_ms;
    std::shared_ptr<IShioajiTransport> made = std::make_shared<SidecarSupervisor>(o, clock_);
    auto hello = made->start();
    if (!hello) {
        made->stop();  // nobody else ever saw it
        // M5-Fix P2-10: an OS / ready-line text (possibly the Windows ANSI code page) becomes an account error message
        return tl::unexpected(core::text::sanitize_utf8(hello.error()));
    }
    slot = made;
    return slot;
}

std::string BrokerFactory::credentials_fingerprint(const std::optional<ShioajiCredentials>& creds) {
    if (!creds) return {};
    std::string buf;
    for (const std::string* f : {&creds->api_key, &creds->secret_key, &creds->ca_path, &creds->ca_password, &creds->person_id}) {
        buf += std::to_string(f->size());
        buf.push_back(':');
        buf += *f;
    }
    buf += creds->simulation ? "|sim" : "|live";
    const core::crypto::WipeOnExit<std::string> wipe(buf);
    const auto digest = core::crypto::sha256(core::crypto::bytes_of(buf));
    return core::crypto::hex_encode(digest);
}

tl::expected<IBroker*, std::string> BrokerFactory::broker(core::BrokerType type, const std::optional<ShioajiCredentials>& creds) {
    auto b = shared_broker(type, creds);
    if (!b) return tl::unexpected(b.error());
    return b->get();
}

tl::expected<std::shared_ptr<IBroker>, std::string> BrokerFactory::shared_broker(core::BrokerType type,
                                                                                 const std::optional<ShioajiCredentials>& creds) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const bool shioaji_type = type == core::BrokerType::ShioajiSim || type == core::BrokerType::ShioajiLive ||
                              type == core::BrokerType::ShioajiTwSim || type == core::BrokerType::ShioajiTwLive;
    const std::string fp = shioaji_type ? credentials_fingerprint(creds) : std::string();
    if (const auto it = brokers_.find(type); it != brokers_.end()) {
        // paper / IBKR never change; a Shioaji adapter is reused only for the SAME credentials (M4 P1-3), and a
        // call without credentials keeps whatever exists (nothing to compare)
        if (!shioaji_type || !creds || it->second.creds_fingerprint == fp) return it->second.broker;
    }
    std::unique_ptr<IBroker> b;
    const auto shioaji = [&](bool tw) -> tl::expected<std::unique_ptr<IBroker>, std::string> {
        if (!creds) return tl::unexpected(std::string("Shioaji accounts need credentials"));
        const SidecarTier tier = tier_of(type);
        if (creds->simulation != (tier == SidecarTier::Sim)) {
            return tl::unexpected(std::string("account mode does not match its sidecar tier (live / sim isolation)"));
        }
        auto sc = ensure_transport(tier);
        if (!sc) return tl::unexpected(sc.error());
        const core::Market mkt = tw ? core::Market::TW : core::Market::US;
        // D05-P1-2: strict data-plane isolation between Live and Sim sidecar adapters
        feeds::MarketDataProvider& md = (tier == SidecarTier::Live) ? market_data(false, mkt) : sim_market_data(mkt);
        market::QuoteBoard& qb = (tier == SidecarTier::Live) ? board_ : sim_board_;
        ShioajiDeps deps{*sc, md, qb, clock_, calendar_, session_pool(tier), cfg_.on_live_quote, cfg_.on_live_book,
                         cfg_.on_live_trade};
        if (tw) return std::unique_ptr<IBroker>(std::make_unique<ShioajiTWBroker>(deps, *creds, cfg_.tw_fees));
        return std::unique_ptr<IBroker>(std::make_unique<ShioajiUSBroker>(deps, *creds, cfg_.us_fee_rate_pct));
    };
    switch (type) {
        case core::BrokerType::Paper:
        case core::BrokerType::PaperTw: {
            PaperOptions o;
            o.market = core::market_of(type);
            o.tw_fees = cfg_.tw_fees;
            o.us_fee_rate = core::Ratio::from_raw(cfg_.us_fee_rate_pct.raw() / 100);
            if (cfg_.paper_quote_board) o.board = &board_;  // M5 event mode: the fresh tape prices paper fills too
            b = std::make_unique<PaperBroker>(o, market_data(true, o.market), clock_, calendar_);
            break;
        }
        case core::BrokerType::Ibkr:
            b = std::make_unique<IbkrStubBroker>(market_data(false, core::Market::US));
            break;
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::ShioajiTwSim:
        case core::BrokerType::ShioajiTwLive: {
            auto made = shioaji(core::market_of(type) == core::Market::TW);
            if (!made) return tl::unexpected(made.error());
            b = std::move(*made);
            break;
        }
    }
    std::shared_ptr<IBroker> made(std::move(b));
    brokers_[type] = Built{made, fp};  // a replaced adapter lives on until its last holder releases it
    return made;
}

std::shared_ptr<IBroker> BrokerFactory::existing_broker(core::BrokerType type) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = brokers_.find(type);
    return it == brokers_.end() ? nullptr : it->second.broker;
}

}  // namespace gt::broker
