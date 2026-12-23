// GridTrader route C - Shioaji v1.8.1 contract, quote, portfolio, and reserve handlers (see native_protocol.hpp).
#include "broker/native/native_protocol.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace gt::broker::native {
namespace {

constexpr std::size_t kMaxSubscriptionQuota = 150;

std::optional<std::string> parse_strict_region(const FeedJson& params) {
    const std::string raw = core::text::ascii_upper(core::text::py_strip(wire_str(field(params, "region"))));
    if (raw.empty() || raw == "TW") return std::string("TW");
    if (raw == "US") return std::string("US");
    return std::nullopt;
}

std::string norm_code(const std::string& raw, const std::string& region) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    if (region == "TW") {
        for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
            if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
                return s.substr(0, s.size() - suf.size());
            }
        }
    }
    return s;
}

bool allowed_exchange_for(const std::string& region, const std::string& ex) noexcept {
    if (region == "TW") return ex == "TSE" || ex == "OTC" || ex == "OES";
    if (region == "US") {
        return ex == "NASDAQ" || ex == "NYSE" || ex == "BATS" || ex == "TXSE" || ex == "ARCA" || ex == "AMEX" || ex == "IEX";
    }
    return false;
}

std::optional<std::string> parse_strict_quote_type(const FeedJson& v) {
    const std::string s = core::text::ascii_lower(core::text::py_strip(wire_str(v)));
    if (s.empty() || s == "tick") return std::string("Tick");
    if (s == "bidask" || s == "bid_ask") return std::string("BidAsk");
    return std::nullopt;
}

tl::expected<AccountSelector, RpcError> select_fence_account(const RequestFence& fence, const std::string& rpc_method,
                                                             bool us) {
    if (!fence.snap) {
        return tl::unexpected(make_unsent_error(rpc_method, -32011, "session snapshot unavailable", "SessionNotFoundError"));
    }
    const AccountSelector& sel = us ? fence.snap->h_acct : fence.snap->s_acct;
    if (!sel.valid() || canonical_account_type(sel.account_type) != (us ? "H" : "S")) {
        return tl::unexpected(make_unsent_error(
            rpc_method, -32022,
            us ? std::string("US H account not available on native session") : std::string("TW S account not available on native session"),
            "AccountNotFoundError"));
    }
    return sel;
}

std::string sub_registry_key(const std::string& region, const std::string& exchange, const std::string& code,
                             const std::string& quote_type, bool odd) {
    return region + "|" + exchange + "|" + code + "|" + quote_type + "|" + (odd ? "1" : "0");
}

}  // namespace

RpcResult native_json_rpc(const RequestFence& fence, const core::IClock& clock, const std::string& rpc_method,
                          const std::string& http_method, const std::string& path, const std::optional<FeedJson>& body,
                          bool is_mutation, InstanceLossCallback on_inst) {
    if (fence.aborted()) {
        return tl::unexpected(make_unsent_error(rpc_method, -32011, "request aborted: session invalidated or caller timed out",
                                                "SessionNotFoundError"));
    }
    const int rem_ms = fence.remaining_ms(clock);
    if (is_mutation && rem_ms < 500) {
        return tl::unexpected(make_unsent_error(rpc_method, -32025,
                                                "remaining deadline < 500ms before mutation dispatch", "QueueExpiredError"));
    }
    if (is_mutation && fence.snap->agent_harness_enabled) {
        return tl::unexpected(make_unsent_error(rpc_method, -32001,
                                                "server agent_harness enabled: unsigned native mutation refused", "AuthError"));
    }

    NativeHttpRequest req;
    req.method = http_method;
    req.path = path;
    req.timeout_ms = std::max(rem_ms, 500);
    req.connect_timeout_ms = std::min(5'000, req.timeout_ms);
    req.is_mutation = is_mutation;
    req.require_auth = true;
    req.cancel_flag = fence.cancel_flag;
    req.kill_flag = is_mutation ? fence.kill_flag : nullptr;
    if (body) req.body = body->dump();

    // P1-04 + P1-01: revalidate kill-latch, deadline, generation AND atomically transition Queued->Claimed immediately BEFORE wire transfer!
    if (is_mutation) {
        if (fence.kill_aborted()) {
            return tl::unexpected(make_unsent_error(rpc_method, -32026,
                                                    "全域急停（Kill Switch）已啟動，已於送出前攔截", "KillSwitchError"));
        }
        if (fence.aborted() || fence.remaining_ms(clock) < 500 || !fence.claim_dispatch()) {
            return tl::unexpected(make_unsent_error(rpc_method, -32025,
                                                    "mutation aborted or timed out before HTTP dispatch", "QueueExpiredError"));
        }
        // Close the check-before-claim window: re-check kill_flag immediately AFTER claiming dispatch and before socket I/O!
        if (fence.kill_aborted()) {
            return tl::unexpected(make_unsent_error(rpc_method, -32026,
                                                    "全域急停（Kill Switch）已啟動，已於送出前攔截", "KillSwitchError"));
        }
    }

    const NativeHttpResponse resp = perform_native_http(fence.snap->endpoint, req);
    if (resp.kill_aborted && !resp.dispatched) {
        return tl::unexpected(make_unsent_error(rpc_method, -32026,
                                                "全域急停（Kill Switch）已啟動，已於送出前攔截", "KillSwitchError"));
    }
    const std::string& expected_inst = fence.snap->instance_id;

    // P1-05: enforce X-Shioaji-Instance on EVERY response (including incomplete transfers if header was received!).
    if (!expected_inst.empty()) {
        if (!resp.instance_id.empty() && resp.instance_id != expected_inst) {
            if (on_inst) {
                try {
                    on_inst(fence.snap->daemon_gen, resp.instance_id);
                } catch (...) {
                }
            }
            return tl::unexpected(map_native_http_error(rpc_method, is_mutation, resp, expected_inst));
        }
        if (resp.transport_ok && (resp.instance_header_count != 1 || resp.instance_id != expected_inst)) {
            return tl::unexpected(map_native_http_error(rpc_method, is_mutation, resp, expected_inst));
        }
    }
    // P0-03: post-response generation check — discard stale reads; preserve invalidated dispatched mutations as Unknown!
    if (fence.aborted()) {
        if (is_mutation && resp.dispatched) {
            if (resp.http_status >= 400) {
                auto error = map_native_http_error(rpc_method, true, resp, expected_inst);
                if (field(error.data, "session_invalid") == true) return tl::unexpected(std::move(error));
            }
            RpcError e;
            e.code = -32000;
            e.method = rpc_method;
            e.message = "session invalidated during mutation (outcome unknown)";
            e.data = FeedJson{{"outcome_unknown", true},
                              {"exc_type", "OrderOutcomeUnknownError"},
                              {"exc_mro", FeedJson::array({"OrderOutcomeUnknownError"})},
                              {"retryable", false}};
            return tl::unexpected(std::move(e));
        }
        return tl::unexpected(make_unsent_error(rpc_method, -32011, "session invalidated during RPC", "SessionNotFoundError"));
    }
    if (!resp.transport_ok || resp.http_status < 200 || resp.http_status >= 300) {
        return tl::unexpected(map_native_http_error(rpc_method, is_mutation, resp, expected_inst));
    }
    if (resp.body.empty()) {
        if (is_mutation) {
            RpcError e;
            e.code = -32000;
            e.method = rpc_method;
            e.message = "empty HTTP 2xx response body on mutation (outcome unknown)";
            e.data = FeedJson{{"outcome_unknown", true},
                              {"exc_type", "OrderOutcomeUnknownError"},
                              {"exc_mro", FeedJson::array({"OrderOutcomeUnknownError"})},
                              {"retryable", false}};
            return tl::unexpected(std::move(e));
        }
        return tl::unexpected(make_unsent_error(rpc_method, -32000, "empty HTTP 2xx body on query"));
    }
    const auto parsed = parse_native_json(resp.body);
    if (!parsed) {
        RpcError e;
        e.code = -32000;
        e.method = rpc_method;
        e.message = "malformed JSON from Shioaji daemon";
        e.data = FeedJson{{"outcome_unknown", is_mutation}, {"retryable", false}};
        if (is_mutation) {
            e.data["exc_type"] = "OrderOutcomeUnknownError";
            e.data["exc_mro"] = FeedJson::array({"OrderOutcomeUnknownError"});
        }
        return tl::unexpected(std::move(e));
    }
    if (parsed->is_object() && (parsed->contains("error") || parsed->contains("error_code") ||
                                parsed->contains("message") || parsed->contains("details"))) {
        auto error = map_native_http_error(rpc_method, is_mutation, resp, expected_inst);
        if (field(error.data, "session_invalid") == true) return tl::unexpected(std::move(error));
    }
    return *parsed;
}

tl::expected<CachedContract, RpcError> resolve_contract(NativeSessionState& st, const RequestFence& fence,
                                                        const core::IClock& clock, const std::string& rpc_method,
                                                        const std::string& region, const std::string& raw_code,
                                                        InstanceLossCallback on_inst) {
    const std::string code = norm_code(raw_code, region);
    if (code.empty()) {
        return tl::unexpected(make_unsent_error(rpc_method, -32602, "missing contract code", "ValueError"));
    }
    const std::string today_tw = core::to_iso(core::to_taipei(clock.now_utc_ms()).local.date);
    {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (const auto it = st.contracts.find({region, code}); it != st.contracts.end()) {
            // P2-07: require same Taipei trading day so stale yesterday contracts never survive rollover!
            if (it->second.code == code && it->second.region == region && it->second.security_type == "STK" &&
                it->second.cached_taipei_day == today_tw && allowed_exchange_for(region, it->second.exchange)) {
                return it->second;
            }
        }
    }
    const std::string path =
        "/api/v1/data/contracts/" + url_encode(code) + "?security_type=STK&region=" + url_encode(region);
    const auto r = native_json_rpc(fence, clock, rpc_method, "GET", path, std::nullopt, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object()) {
        return tl::unexpected(make_unsent_error(rpc_method, -32020, "contract response is not an object", "NotFoundError"));
    }
    // P0-04: NEVER substitute a returned code, region, security_type, or disallowed exchange!
    const std::string ret_code = norm_code(wire_str(field(*r, "code")), region);
    const std::string ret_region = core::text::ascii_upper(core::text::py_strip(wire_str(field(*r, "region"))));
    const std::string ret_st = core::text::ascii_upper(core::text::py_strip(wire_str(field(*r, "security_type"))));
    const std::string ret_ex = core::text::ascii_upper(core::text::py_strip(wire_str(field(*r, "exchange"))));
    if (ret_code != code || (!ret_region.empty() && ret_region != region) || ret_st != "STK" ||
        !allowed_exchange_for(region, ret_ex)) {
        return tl::unexpected(make_unsent_error(rpc_method, -32020,
                                                "contract identity mismatch for " + code + " (fail-closed)",
                                                "ContractMismatchError"));
    }
    CachedContract cc{region, code, ret_ex, "STK", today_tw, *r};
    if (!fence.aborted()) {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap == fence.snap) st.contracts[{region, code}] = cc;
    }
    return cc;
}

FeedJson normalize_snapshot_wire(const FeedJson& raw_snap, std::string_view region_hint) {
    if (!raw_snap.is_object()) return raw_snap;
    FeedJson out = raw_snap;
    std::string region = core::text::ascii_upper(wire_str(field(out, "region")));
    if (region.empty()) region = std::string(region_hint);
    constexpr std::int64_t kMinMs = 946'684'800'000LL;         // 2000-01-01 UTC
    constexpr std::int64_t kMaxMs = 4'102'444'800'000LL;       // 2100-01-01 UTC
    constexpr std::int64_t kMinNs = 946'684'800'000'000'000LL; // 2000-01-01 UTC ns
    constexpr std::int64_t kMaxNs = 4'102'444'800'000'000'000LL;
    constexpr std::int64_t kTaipeiOffsetNs = 8LL * 3600LL * 1'000'000'000LL;
    if (region == "TW") {
        // P1-13 + P1-17: real Shioaji 1.8.1 TW Snapshot is 22 fields with NO `datetime` and Taipei wall-clock `ts` (+8h ns);
        // if explicit `datetime` is present, compute from it; otherwise convert Taipei wall-clock `ts` to true UTC ns!
        const std::string dt = wire_str(field(out, "datetime"));
        if (!dt.empty()) {
            const auto utc_ms = core::parse_iso8601_utc_ms(dt, core::NaiveTz::Taipei);
            if (utc_ms && *utc_ms >= kMinMs && *utc_ms <= kMaxMs) {
                out["ts"] = *utc_ms * 1'000'000LL;
            } else {
                out["ts"] = nullptr;
            }
        } else if (const auto raw_ts = strict_json_int64(field(out, "ts"))) {
            const std::int64_t utc_ns = *raw_ts - kTaipeiOffsetNs;
            if (utc_ns >= kMinNs && utc_ns <= kMaxNs) {
                out["ts"] = utc_ns;
            } else {
                out["ts"] = nullptr;
            }
        } else {
            out["ts"] = nullptr;
        }
    } else if (region == "US") {
        // P1-17: US snapshots carry UTC epoch nanoseconds (1e17..4.1e18); reject wrong-unit values!
        if (const auto ns = strict_json_int64(field(out, "ts"))) {
            constexpr std::int64_t kMinUsNs = 1'000'000'000'000'000'000LL;
            if (*ns < kMinUsNs || *ns > kMaxNs) out["ts"] = nullptr;
        } else {
            out["ts"] = nullptr;
        }
    }
    return out;
}

RpcResult handle_contract_fetch(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                const FeedJson& params, InstanceLossCallback on_inst) {
    const auto region = parse_strict_region(params);
    if (!region) return tl::unexpected(make_unsent_error("contract.fetch", -32602, "invalid region", "ValueError"));
    const std::string path = "/api/v1/data/contracts?security_type=STK&region=" + url_encode(*region);
    const auto r = native_json_rpc(fence, clock, "contract.fetch", "GET", path, std::nullopt, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    const FeedJson& list = field(*r, "contracts");
    if (!list.is_array() || list.empty()) {
        return tl::unexpected(make_unsent_error("contract.fetch", -32000, "contracts field is missing, non-array, or empty"));
    }
    // P0-04: validate EVERY staged entry (type, region, exchange, uniqueness) BEFORE replacing known-good cache!
    const std::string today_tw = core::to_iso(core::to_taipei(clock.now_utc_ms()).local.date);
    std::map<std::pair<std::string, std::string>, CachedContract> staged;
    std::set<std::pair<std::string, std::string>> conflicted;
    std::int64_t skipped_invalid = 0, skipped_duplicate = 0;
    for (const FeedJson& item : list) {
        if (!item.is_object()) { ++skipped_invalid; continue; }
        const std::string code = norm_code(wire_str(field(item, "code")), *region);
        const std::string ex = core::text::ascii_upper(wire_str(field(item, "exchange")));
        const std::string st_s = core::text::ascii_upper(wire_str(field(item, "security_type")));
        const std::string reg_s = core::text::ascii_upper(wire_str(field(item, "region")));
        if (code.empty() || !allowed_exchange_for(*region, ex) || st_s != "STK" || (!reg_s.empty() && reg_s != *region)) {
            ++skipped_invalid; continue;
        }
        const auto key = std::make_pair(*region, code);
        if (conflicted.contains(key)) { ++skipped_invalid; continue; }
        if (const auto ex_it = staged.find(key); ex_it != staged.end()) {
            if (ex_it->second.exchange == ex) { ++skipped_duplicate; }
            else { staged.erase(ex_it); conflicted.insert(key); skipped_invalid += 2; }
            continue;
        }
        staged.emplace(key, CachedContract{*region, code, ex, "STK", today_tw, item});
    }
    if (staged.empty())
        return tl::unexpected(make_unsent_error("contract.fetch", -32000, "no valid STK contracts in bulk fetch"));
    const std::int64_t total = static_cast<std::int64_t>(staged.size());
    if (!fence.aborted()) {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap == fence.snap) {
            for (auto it = st.contracts.begin(); it != st.contracts.end();)
                it = (it->first.first == *region) ? st.contracts.erase(it) : std::next(it);
            for (auto& [k, v] : staged) st.contracts[k] = std::move(v);
        }
    }
    return FeedJson{{"ok", true}, {"status", "Fetched"}, {"region", *region}, {"total", total},
                    {"skipped_invalid", skipped_invalid}, {"skipped_duplicate", skipped_duplicate}};
}

RpcResult handle_contract_get(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                              const FeedJson& params, InstanceLossCallback on_inst) {
    const auto region = parse_strict_region(params);
    if (!region) return tl::unexpected(make_unsent_error("contract.get", -32602, "invalid region", "ValueError"));
    const std::string code = norm_code(wire_str(field(params, "code")), *region);
    const auto cc = resolve_contract(st, fence, clock, "contract.get", *region, code, std::move(on_inst));
    if (!cc) return tl::unexpected(cc.error());
    return FeedJson{{"contract", cc->raw}};
}

RpcResult handle_contract_info(NativeSessionState&, const RequestFence& fence, const core::IClock& clock,
                               const FeedJson& params, InstanceLossCallback on_inst) {
    const auto region = parse_strict_region(params);
    if (!region) return tl::unexpected(make_unsent_error("contract.info", -32602, "invalid region", "ValueError"));
    const std::string code = norm_code(wire_str(field(params, "code")), *region);
    if (code.empty()) return tl::unexpected(make_unsent_error("contract.info", -32602, "missing contract code", "ValueError"));
    const std::string path =
        "/api/v1/data/contracts/" + url_encode(code) + "/info?security_type=STK&region=" + url_encode(*region);
    const auto r = native_json_rpc(fence, clock, "contract.info", "GET", path, std::nullopt, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object()) {
        // H11: non-object stock_info is malformed (-32000 -> fail-closed status_unknown), NEVER ContractNotFoundError (-32020)!
        return tl::unexpected(make_unsent_error("contract.info", -32000, "stock_info payload is not an object"));
    }
    // P0-04 + P1-14 (Rule 8) + P1-20: validate code & dataset; accept Shioaji 1.8.1 Optional[int] disposition_level: null
    // as level 0 when key or StockInfo schema is explicitly present, while rejecting missing/corrupt/negative values!
    const std::string ret_code = norm_code(wire_str(field(*r, "code")), *region);
    const std::string dataset = core::text::ascii_upper(wire_str(field(*r, "dataset")));
    const std::string want_ds = (*region == "US") ? "US/STK" : "TW/STK";
    if (ret_code != code || (!dataset.empty() && dataset != want_ds)) {
        return tl::unexpected(make_unsent_error("contract.info", -32000, "stock_info code/dataset mismatch"));
    }
    FeedJson normalized_info = *r;
    if (*region == "TW") {
        const bool has_dl_key = normalized_info.contains("disposition_level");
        const bool has_stockinfo_bools = normalized_info.contains("margin_shortable") &&
                                         field(normalized_info, "margin_shortable").is_boolean();
        if (!has_dl_key && !has_stockinfo_bools) {
            return tl::unexpected(make_unsent_error("contract.info", -32000, "TW stock_info missing disposition_level"));
        }
        const FeedJson& dl = field(normalized_info, "disposition_level");
        if (dl.is_null()) {
            normalized_info["disposition_level"] = 0;
        } else {
            const auto parsed_dl = strict_json_int64(dl);
            if (!parsed_dl || *parsed_dl < 0 || *parsed_dl > 10) {
                return tl::unexpected(
                    make_unsent_error("contract.info", -32000, "TW stock_info has invalid disposition_level"));
            }
        }
    }
    return FeedJson{{"stock_info", std::move(normalized_info)}};
}

RpcResult handle_quote_subscribe(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                 const FeedJson& params, bool subscribe, InstanceLossCallback on_inst) {
    const std::string rpc_method = subscribe ? "quote.subscribe" : "quote.unsubscribe";
    const auto region = parse_strict_region(params);
    const auto qtype = parse_strict_quote_type(field(params, "quote_type"));
    if (!region || !qtype) {
        return tl::unexpected(make_unsent_error(rpc_method, -32602, "invalid region or quote_type", "ValueError"));
    }
    const std::string code = norm_code(wire_str(field(params, "code")), *region);
    const bool odd = (*region == "TW") && field(params, "intraday_odd").is_boolean() && field(params, "intraday_odd").get<bool>();
    const auto cc = resolve_contract(st, fence, clock, rpc_method, *region, code, on_inst);
    if (!cc) return tl::unexpected(cc.error());

    const std::string reg_key = sub_registry_key(*region, cc->exchange, cc->code, *qtype, odd);
    bool reserved_slot = false;
    if (subscribe) {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap != fence.snap) {
            return tl::unexpected(make_unsent_error(rpc_method, -32011, "session changed before subscribe", "SessionNotFoundError"));
        }
        if (st.subscriptions.count(reg_key) == 0) {
            if (st.subscriptions.size() >= kMaxSubscriptionQuota) {
                return tl::unexpected(make_unsent_error(rpc_method, -32000,
                                                        "shared 150-subscription quote budget exhausted", "QuotaExceededError"));
            }
            st.subscriptions.insert(reg_key);
            reserved_slot = true;
        }
    }

    FeedJson body = FeedJson::object();
    body["security_type"] = cc->security_type;
    if (*region == "TW") {
        body["region"] = "TW";
        body["exchange"] = cc->exchange;
        body["code"] = cc->code;
        body["target_code"] = nullptr;
        body["quote_type"] = *qtype;
        body["intraday_odd"] = odd;
    } else {
        body["exchange"] = cc->exchange;
        body["code"] = cc->code;
        body["quote_type"] = *qtype;
    }

    const std::string path = subscribe ? "/api/v1/stream/subscribe" : "/api/v1/stream/unsubscribe";
    const auto r = native_json_rpc(fence, clock, rpc_method, "POST", path, body, false, std::move(on_inst));
    const bool ack_ok = r && r->is_object() && field(*r, "success").is_boolean() && field(*r, "success").get<bool>();
    if (!ack_ok) {
        // P2-04: release reserved slot ONLY on definitive failure (not on timeout/transport ambiguity).
        const bool definite_fail = (r.has_value()) || (!r.error().timeout && !r.error().transport);
        if (subscribe && reserved_slot && definite_fail) {
            const std::lock_guard<std::mutex> lock(st.mu);
            st.subscriptions.erase(reg_key);
        }
        if (!r) return tl::unexpected(r.error());
        return tl::unexpected(make_unsent_error(rpc_method, -32000, "quote stream request returned success=false"));
    }
    if (!subscribe) {
        const std::lock_guard<std::mutex> lock(st.mu);
        st.subscriptions.erase(reg_key);
    }
    return FeedJson{{"ok", true}, {"region", *region}, {"code", cc->code}, {"quote_type", *qtype}, {"intraday_odd", odd}};
}

RpcResult handle_quote_snapshots(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                 const FeedJson& params, InstanceLossCallback on_inst) {
    const auto region = parse_strict_region(params);
    if (!region) return tl::unexpected(make_unsent_error("quote.snapshots", -32602, "invalid region", "ValueError"));
    const bool skip_missing = field(params, "skip_missing").is_boolean() && field(params, "skip_missing").get<bool>();
    const FeedJson& codes_v = field(params, "codes");
    if (!codes_v.is_array() || codes_v.empty())
        return tl::unexpected(make_unsent_error("quote.snapshots", -32602, "codes must be a non-empty array", "ValueError"));
    FeedJson contracts = FeedJson::array(), missing = FeedJson::array();
    std::map<std::string, std::size_t> counts;
    for (const FeedJson& item : codes_v) {
        const std::string code = norm_code(wire_str(item), *region);
        if (code.empty() || counts.contains(code)) continue;
        const auto cc = resolve_contract(st, fence, clock, "quote.snapshots", *region, code, on_inst);
        if (!cc) {
            if (!skip_missing || cc.error().code != -32020) return tl::unexpected(cc.error());
            missing.push_back(code);
            continue;
        }
        counts.emplace(cc->code, 0);
        contracts.push_back(FeedJson{{"security_type", cc->security_type}, {"region", cc->region},
                                     {"exchange", cc->exchange}, {"code", cc->code}});
    }
    FeedJson rows = FeedJson::array();
    if (!contracts.empty()) {
        auto r = native_json_rpc(fence, clock, "quote.snapshots", "POST", "/api/v1/data/snapshots",
                                 FeedJson{{"contracts", std::move(contracts)}}, false, std::move(on_inst));
        if (!r) return tl::unexpected(r.error());
        if (!r->is_array()) return tl::unexpected(make_unsent_error("quote.snapshots", -32000, "snapshots response is not an array"));
        rows = std::move(*r);
    }
    // Quarantine unidentifiable batch rows. Never accept a foreign code or any copy of a duplicate.
    const auto key = [&](const FeedJson& row) {
        const auto& value = field(row, "code");
        return value.is_string() ? norm_code(wire_str(value), *region) : std::string{};
    };
    std::size_t malformed = 0;
    for (const auto& row : rows) {
        const auto code = key(row);
        if (code.empty() && counts.size() > 1) { ++malformed; continue; }
        const auto it = counts.find(code);
        if (it == counts.end()) return tl::unexpected(make_unsent_error("quote.snapshots", -32000, "missing or foreign snapshot code"));
        ++it->second;
    }
    if (counts.size() == 1 && rows.size() > 1)
        return tl::unexpected(make_unsent_error("quote.snapshots", -32000, "duplicate snapshot for single code"));
    FeedJson snaps = FeedJson::array(), absent = FeedJson::array(), duplicates = FeedJson::array();
    for (const auto& row : rows) {
        const auto code = key(row);
        if (!code.empty() && counts.at(code) == 1) snaps.push_back(normalize_snapshot_wire(row, *region));
    }
    for (const auto& [code, count] : counts) {
        if (count != 1) absent.push_back(code);
        if (count > 1) duplicates.push_back(code);
    }
    FeedJson issues{{"missing_count", absent.size()}, {"duplicate_count", duplicates.size()}, {"malformed_count", malformed},
                    {"missing_codes", std::move(absent)}, {"duplicate_codes", std::move(duplicates)}};
    FeedJson out{{"snapshots", std::move(snaps)}, {"snapshot_issues", std::move(issues)}};
    if (skip_missing) out["missing"] = std::move(missing);
    return out;
}

RpcResult handle_account_positions(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                   InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("account.positions", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_fence_account(fence, "account.positions", *us);
    if (!acct) return tl::unexpected(acct.error());
    FeedJson body = acct->to_json();
    if (*us) {
        body["region"] = "US";
    } else {
        std::string unit = wire_str(field(params, "unit"));
        if (unit.empty()) unit = "Share";
        if (unit != "Share" && unit != "Common") {
            return tl::unexpected(make_unsent_error("account.positions", -32602, "invalid TW position unit", "ValueError"));
        }
        body["unit"] = unit;
    }
    auto r =
        native_json_rpc(fence, clock, "account.positions", "POST", "/api/v1/portfolio/position_unit", body, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_array()) return tl::unexpected(make_unsent_error("account.positions", -32000, "positions response is not an array"));
    // P1-16: reject malformed/mismatched position rows instead of silently dropping holdings!
    for (FeedJson& row : *r) {
        if (!row.is_object() || wire_str(field(row, "code")).empty()) {
            return tl::unexpected(make_unsent_error("account.positions", -32000, "malformed position row in broker response"));
        }
        const auto q = wire_ratio(field(row, "quantity"));
        if (!q || q->raw() < 0) {
            return tl::unexpected(make_unsent_error("account.positions", -32000, "negative or malformed position quantity"));
        }
        const std::string dir = core::text::ascii_lower(wire_str(field(row, "direction")));
        if (!dir.empty() && dir != "buy" && dir != "sell") {
            return tl::unexpected(make_unsent_error("account.positions", -32000, "invalid position direction: " + dir));
        }
        const std::string atype = canonical_account_type(wire_str(field(row, "account_type")));
        if (!atype.empty() && atype != (*us ? "H" : "S")) {
            return tl::unexpected(make_unsent_error("account.positions", -32000, "position account type mismatch"));
        }
        if (!atype.empty()) row["account_type"] = atype;
    }
    return FeedJson{{"positions", *r}};
}

RpcResult handle_account_balance(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                 InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("account.balance", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_fence_account(fence, "account.balance", *us);
    if (!acct) return tl::unexpected(acct.error());
    FeedJson body = acct->to_json();
    if (*us) body["currency"] = "USD";
    auto r = native_json_rpc(fence, clock, "account.balance", "POST", "/api/v1/portfolio/account_balance", body, false,
                                   std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object()) {
        return tl::unexpected(make_unsent_error("account.balance", -32000, "balance response is null or non-object"));
    }
    const std::string atype = canonical_account_type(wire_str(field(*r, "account_type")));
    if (!atype.empty() && atype != (*us ? "H" : "S")) {
        return tl::unexpected(make_unsent_error("account.balance", -32000, "balance account type mismatch"));
    }
    if (!atype.empty()) (*r)["account_type"] = atype;
    if (*us) {
        const std::string ccy = core::text::ascii_upper(wire_str(field(*r, "currency")));
        if (ccy != "USD" || !wire_px(field(*r, "buying_power")).has_value() ||
            !wire_px(field(*r, "balance")).has_value()) {
            return tl::unexpected(make_unsent_error("account.balance", -32000,
                                                    "US balance missing canonical H/USD buying_power or balance"));
        }
    }
    return FeedJson{{"balance", *r}};
}

RpcResult handle_account_settlements(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                     InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("account.settlements", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_fence_account(fence, "account.settlements", *us);
    if (!acct) return tl::unexpected(acct.error());
    const auto r = native_json_rpc(fence, clock, "account.settlements", "POST", "/api/v1/portfolio/settlements", acct->to_json(),
                                   false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    return FeedJson{{"settlements", *r}};
}

RpcResult handle_stock_reserve(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                               const FeedJson& params, InstanceLossCallback on_inst) {
    const auto acct = select_fence_account(fence, "stock.reserve", false);
    if (!acct) return tl::unexpected(acct.error());
    const std::string code = norm_code(wire_str(field(params, "code")), "TW");
    // P1-14: strict exact integer share count (no float truncation!).
    const auto share = strict_json_int64(field(params, "share"));
    if (code.empty() || !share || *share <= 0) {
        return tl::unexpected(make_unsent_error("stock.reserve", -32602, "invalid reserve code or integral share", "ValueError"));
    }
    const auto cc = resolve_contract(st, fence, clock, "stock.reserve", "TW", code, on_inst);
    if (!cc) return tl::unexpected(cc.error());

    FeedJson body = acct->to_json();
    body["contract"] = FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", cc->exchange}, {"code", cc->code}};
    body["share"] = *share;
    const auto r =
        native_json_rpc(fence, clock, "stock.reserve", "POST", "/api/v1/order/reserve_stock", body, true, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    const auto make_reserve_unk = [](std::string msg) {
        RpcError e;
        e.code = -32000;
        e.method = "stock.reserve";
        e.message = std::move(msg);
        e.data = FeedJson{{"outcome_unknown", true},
                          {"exc_type", "OrderOutcomeUnknownError"},
                          {"exc_mro", FeedJson::array({"OrderOutcomeUnknownError"})},
                          {"retryable", false}};
        return tl::unexpected(std::move(e));
    };
    if (!r->is_object() || !field(*r, "status").is_boolean()) {
        return make_reserve_unk("reserve_stock returned malformed response (outcome unknown)");
    }
    // R8-10 + R9-11: ambiguous non-string/empty error or contradictory nested response MUST stay OutcomeUnknown!
    const FeedJson& raw_err = field(*r, "error");
    if (!raw_err.is_null() && (!raw_err.is_string() || core::text::py_strip(raw_err.get_ref<const std::string&>()).empty())) {
        return make_reserve_unk("reserve_stock returned ambiguous non-string error field (outcome unknown)");
    }
    const bool status_true = field(*r, "status").get<bool>();
    const FeedJson& nested = field(*r, "response");
    if (!nested.is_null()) {
        if (!nested.is_object()) return make_reserve_unk("reserve_stock returned non-object nested response");
        const FeedJson& nst = field(nested, "status");
        const FeedJson& nerr = field(nested, "error");
        // R10-12 + R11-18: explicit status:null OR non-bool nested status/error MUST stay OutcomeUnknown!
        if (nested.contains("status") && !nst.is_boolean()) {
            return make_reserve_unk("reserve_stock returned non-boolean nested status (outcome unknown)");
        }
        if (!nerr.is_null() && (!nerr.is_string() || core::text::py_strip(nerr.get_ref<const std::string&>()).empty())) {
            return make_reserve_unk("reserve_stock returned malformed nested error field (outcome unknown)");
        }
        const bool nested_true = nst.is_boolean() && nst.get<bool>();
        const bool nested_false = nst.is_boolean() && !nst.get<bool>();
        if ((status_true && (nested_false || !nerr.is_null())) ||
            (!status_true && nested_true) || (nested_true && (!raw_err.is_null() || !nerr.is_null()))) {
            return make_reserve_unk("reserve_stock returned contradictory outer/nested status (outcome unknown)");
        }
    }
    // R10-12 + R11-18 + R12-18: validate ALL echo types & contract/account/share fields BEFORE Rejected OR Accepted!
    auto check_reserve_obj = [&](const FeedJson& o) -> bool {
        if (!o.is_object()) return true;
        const FeedJson& c = field(o, "contract"); const FeedJson& a = field(o, "account");
        if ((!c.is_null() && !c.is_object()) || (!a.is_null() && !a.is_object())) return false;
        for (const FeedJson* sv : {&field(o, "code"), &field(o, "symbol"), &field(c, "code")}) {
            if (sv->is_null()) continue;
            if (!sv->is_string()) return false;
            const std::string nc = norm_code(sv->get_ref<const std::string&>(), "TW");
            if (!nc.empty() && nc != cc->code) return false;
        }
        const std::array<std::pair<const char*, std::string_view>, 3> c_checks{{
            {"exchange", cc->exchange}, {"region", "TW"}, {"security_type", "STK"}}};
        for (const auto& kv : c_checks) {
            const FeedJson& cv = field(c, kv.first);
            if (cv.is_null()) continue;
            if (!cv.is_string()) return false;
            const std::string got = core::text::ascii_upper(std::string(core::text::py_strip(cv.get_ref<const std::string&>())));
            if (!got.empty() && got != core::text::ascii_upper(kv.second)) return false;
        }
        for (const char* sk : {"share", "reserved_share"}) {
            const FeedJson& shv = field(o, sk);
            if (shv.is_null()) continue;
            const auto parsed = strict_json_int64(shv);
            if (!parsed || *parsed != *share) return false;
        }
        const std::array<std::pair<const char*, std::string_view>, 3> acct_checks{{
            {"account_id", acct->account_id}, {"broker_id", acct->broker_id}, {"account_type", "S"}}};
        for (const auto& kv : acct_checks) {
            const FeedJson& av = field(a, kv.first);
            if (av.is_null()) continue;
            if (!av.is_string()) return false;
            std::string got = core::text::ascii_upper(std::string(core::text::py_strip(av.get_ref<const std::string&>())));
            if (std::string_view(kv.first) == "account_type") got = canonical_account_type(got);
            if (!got.empty() && got != core::text::ascii_upper(kv.second)) return false;
        }
        return true;
    };
    auto check_tree = [&](const FeedJson& root) -> bool {
        const FeedJson& iv = field(root, "info"); const FeedJson& dv = field(root, "data");
        return (iv.is_null() || iv.is_string() || iv.is_object()) && (dv.is_null() || dv.is_object()) &&
               check_reserve_obj(root) && check_reserve_obj(iv) && check_reserve_obj(dv);
    };
    if (!reserve_exchanges_agree(*r, cc->exchange) || !check_tree(*r) || (nested.is_object() && !check_tree(nested))) {
        return make_reserve_unk("reserve_stock returned malformed or mismatched contract/account/share echo (outcome unknown)");
    }
    if (!status_true) {
        const FeedJson& iv = field(*r, "info");
        const std::string raw_info = iv.is_string() ? iv.get<std::string>() : std::string();
        const std::string clean = core::text::user_facing_broker_error(raw_info, /*allow_retry_hint=*/false);
        std::string compact;
        for (char c : clean) {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') compact.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        const bool bad_tok = compact.empty() || compact.find("status=false") != std::string::npos ||
                             compact.find("status!=true") != std::string::npos || compact.find("status=0") != std::string::npos;
        FeedJson resp_out = *r;
        resp_out["status"] = false;
        const std::string clean_msg =
            bad_tok ? std::string("券商未接受本次預扣，尚未送出賣單。系統將自動重新確認，您也可以查看可用庫存及券商交易限制。") : clean;
        if (iv.is_object()) resp_out["msg"] = clean_msg;
        else resp_out["info"] = clean_msg;
        return FeedJson{{"response", std::move(resp_out)}};
    }
    if (!raw_err.is_null()) return make_reserve_unk("reserve_stock returned status=true alongside non-null error");
    const FeedJson& rc = field(*r, "contract"); const FeedJson& ra = field(*r, "account");
    const auto echo_share = strict_json_int64(field(*r, "share"));
    const bool full_match = (norm_code(wire_str(field(rc, "code")), "TW") == cc->code) &&
                            (core::text::ascii_upper(wire_str(field(rc, "exchange"))) == core::text::ascii_upper(cc->exchange)) &&
                            (wire_str(field(ra, "broker_id")) == acct->broker_id) &&
                            (wire_str(field(ra, "account_id")) == acct->account_id) &&
                            canonical_account_type(wire_str(field(ra, "account_type"))) == "S" && (echo_share && *echo_share == *share);
    if (!full_match) return make_reserve_unk("reserve_stock echoed mismatched contract/account/share (outcome unknown)");
    return FeedJson{{"response", *r}};
}

RpcResult handle_stock_reserve_query(const RequestFence& fence, const core::IClock& clock, bool detail,
                                     InstanceLossCallback on_inst) {
    const std::string rpc_name = detail ? "stock.reserve_detail" : "stock.reserve_summary";
    const auto acct = select_fence_account(fence, rpc_name, false);
    if (!acct) return tl::unexpected(acct.error());
    const std::string path = detail ? "/api/v1/order/stock_reserve_detail" : "/api/v1/order/stock_reserve_summary";
    const auto r = native_json_rpc(fence, clock, rpc_name, "POST", path, acct->to_json(), false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object() || !field(*r, "error").is_null()) {
        return tl::unexpected(make_unsent_error(rpc_name, -32000, "stock_reserve query returned error or non-object"));
    }
    const FeedJson& inner = field(*r, "response");
    const FeedJson& stocks = field(*r, "stocks").is_array()
                                 ? field(*r, "stocks")
                                 : (inner.is_object() ? field(inner, "stocks") : field(*r, "stocks"));
    if (!stocks.is_array()) {
        return tl::unexpected(make_unsent_error(rpc_name, -32000, "malformed stock_reserve query response"));
    }
    return FeedJson{{"stocks", stocks}};
}

RpcResult handle_session_usage(const RequestFence& fence, const core::IClock& clock, InstanceLossCallback on_inst) {
    const auto r =
        native_json_rpc(fence, clock, "session.usage", "GET", "/api/v1/auth/usage", std::nullopt, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    // P3-01: validate ALL integer counters on usage response!
    const auto conns = strict_json_int64(field(*r, "connections"));
    const auto bytes = strict_json_int64(field(*r, "bytes"));
    if (!r->is_object() || !conns || *conns < 0 || !bytes || *bytes < 0) {
        return tl::unexpected(make_unsent_error("session.usage", -32000, "malformed /auth/usage response"));
    }
    for (const char* opt_k : {"limit_bytes", "remaining_bytes"}) {
        if (r->contains(opt_k) && !field(*r, opt_k).is_null()) {
            const auto v = strict_json_int64(field(*r, opt_k));
            if (!v || *v < 0) {
                return tl::unexpected(make_unsent_error("session.usage", -32000, std::string("malformed /auth/usage ") + opt_k));
            }
        }
    }
    return *r;
}

RpcResult handle_session_ca_expiry(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                   InstanceLossCallback on_inst) {
    std::string pid = std::string(core::text::py_strip(wire_str(field(params, "person_id"))));
    if (pid.empty() && fence.snap) {
        if (!fence.snap->s_acct.person_id.empty()) pid = fence.snap->s_acct.person_id;
        else if (!fence.snap->h_acct.person_id.empty()) pid = fence.snap->h_acct.person_id;
    }
    if (pid.empty()) return FeedJson{{"expires_at", nullptr}};
    const std::string path = "/api/v1/auth/ca_expiretime?person_id=" + url_encode(pid);
    const auto r =
        native_json_rpc(fence, clock, "session.ca_expiry", "GET", path, std::nullopt, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object()) return tl::unexpected(make_unsent_error("session.ca_expiry", -32000, "malformed ca_expiretime response"));
    const std::string ret_pid = wire_str(field(*r, "person_id"));
    if (!ret_pid.empty() && ret_pid != pid) {
        return tl::unexpected(make_unsent_error("session.ca_expiry", -32013, "ca_expiretime person_id mismatch", "CaActivationError"));
    }
    const std::string exp = wire_str(field(*r, "expire_time"));
    if (!exp.empty()) return FeedJson{{"expires_at", exp}};
    if (!field(*r, "expires_at").is_null()) return FeedJson{{"expires_at", field(*r, "expires_at")}};
    return FeedJson{{"expires_at", nullptr}};
}

}  // namespace gt::broker::native
