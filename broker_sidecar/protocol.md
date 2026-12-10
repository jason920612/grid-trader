# GridTrader Broker Sidecar Protocol — v1.0 (M0, M1/M2-hardened)

`broker_sidecar/sidecar.py` is an ultra-thin, stdlib-only Python process that wraps the Shioaji SDK
(SinoPac, pinned to the 1.8.x synchronous client) for the C++20 backend. `fake_sidecar.py` implements the
**identical** protocol with a deterministic in-process exchange for automated tests.

Design rules

* **One process per tier.** `--tier live` and `--tier sim` are separate OS processes. A sidecar refuses
  `session.open` whose `simulation` flag does not match its tier (`TIER_MISMATCH`), so a bug can never route a
  live order through the simulation process or vice versa. The live tier additionally requires `ca_path` +
  `ca_passwd` (CA activation) on `session.open`.
* **Thin.** No business logic, no persistence, no retries: validation is protocol-level only (types, enums,
  decimal syntax). Grid / risk / reconciliation logic lives in C++.
* **Pass-through.** SDK statuses (`PendingSubmit`, `PreSubmitted`, `Submitted`, `PartFilled`, `Filled`,
  `Cancelled`, `Failed`, `Inactive`), operation codes and exception **class names** are forwarded verbatim.
* **Decimals are strings.** On the wire every JSON number is an integer. Prices, amounts, ratios, SDK
  `Decimal` and `float` values are JSON strings in plain fixed-point form `-?\d+(\.\d*[1-9])?` — never an
  exponent (`1e-05` travels as `"0.00001"`, `Decimal('1E+3')` as `"1000"`), never trailing fractional zeros
  (`"612.50"` → `"612.5"`), never `"-0"`. Non-finite values (`NaN`, `±Inf`) travel as `null`. The C++ side
  parses the strings into fixed-point int64 and rejects JSON floats outright. Integers (quantities, `*_ns`
  timestamps, counters) stay integers.
* **Timestamps always carry their zone.** Every datetime on the wire is ISO-8601 with an explicit UTC offset:
  Shioaji's naive datetimes are Asia/Taipei wall time and are sent with `+08:00`
  (`"2026-12-07T09:01:02.123456+08:00"`); an aware datetime keeps its own offset; epoch values travel as
  integers (`*_ns`, UTC). Plain dates (`"2026-12-07"`) and times of day stay as they are. The C++ side parses
  wire timestamps with `NaiveTz::RejectNaive`: a naive datetime is a protocol error, never silently UTC.
* **Generic conversion (`to_wire`).** dicts / mappings (`keys()`), lists / tuples / sets, any other *sequence*
  (`__iter__` + `__len__`, e.g. Shioaji's `DealsView`), enums (→ raw `.value`), models (`model_dump()` /
  `dict()` / `to_dict()`), date/time (`isoformat()`; a naive datetime gets `+08:00`), bytes (→ hex) and plain objects (public attributes, also
  `__slots__` / native getter objects without `__dict__`) are converted recursively (depth ≤ 16).
* **Stdlib only:** `socket json threading queue sys os hashlib gc time signal` (+ the lazily imported
  `shioaji` SDK). Never `asyncio`, `logging`, `decimal`, `sqlite3`, `pydantic`, `fastapi`, `pandas`, `numpy`.

## 1. Process lifecycle

```
C++ backend                                          sidecar (python -I -B sidecar.py --tier sim ...)
  spawn(stdin=pipe, stdout=pipe, stderr=log)  ───▶
  write "<token>\n" to stdin                  ───▶   reads token (32..512 chars, [A-Za-z0-9_-])
                                              ◀───   binds UDS / 127.0.0.1 port, prints ONE ready line:
                                                     {"event":"ready","transport":"tcp","host":"127.0.0.1",
                                                      "port":54321,"pid":4242,"tier":"sim","protocol_version":"1.0"}
  connect; first line = sys.hello{token}      ───▶   constant-time token check; token is consumed;
                                                     listener is closed (exactly one client per lifetime)
  ... requests / responses / events ...
  close stdin (or die)                        ───▶   stdin EOF ⇒ logout every session ⇒ exit 0
```

* **Token:** written by the parent as the first stdin line, never on argv/env. Valid exactly once. Up to 3
  failed authentication attempts are tolerated (local port-race protection), then the sidecar exits with 4.
  The `sys.hello` must arrive within 5 s of connecting.
* **Linux transport:** `--unix-socket PATH`. The socket is created under `umask 0177` and `chmod 0600`
  (owner only); a stale socket file at PATH is replaced; the file is removed on exit. Put it in a 0700
  directory (e.g. `$XDG_RUNTIME_DIR/gridtrader/`). The token is verified on UDS too (defense in depth).
* **Windows transport:** `--tcp-host 127.0.0.1 --tcp-port 0` (loopback only — any other host is rejected;
  `0` = random port announced in the ready line) + the stdin token.
* **Termination** (all log out every session first, bounded by 5 s): stdin EOF, `sys.shutdown`, client
  disconnect, SIGTERM/SIGINT/SIGHUP. Exit codes: `0` clean, `1` socket write error, `2` bad CLI,
  `3` no valid token within `--token-timeout` (default 30 s), `4` authentication failures, `5` cannot listen.
* After a successful `session.open` the sidecar runs `gc.collect(); gc.freeze()` so long-lived SDK objects
  leave the collected generations (no GC pauses on the tick path).

## 2. Framing

NDJSON: one UTF-8 JSON object per line, terminated by `\n`, max **16 MiB** per line in BOTH directions,
announced as `sys.hello` → `max_line_bytes` (the C++ client adopts it, clamped to [64 KiB, 32 MiB]; M3 P1-2). An
incoming request above the cap ⇒ error + disconnect. The sidecar never WRITES a line above the cap: an oversized
reply becomes `INTERNAL_ERROR` (`data.result_bytes`, `data.max_line_bytes`; a mutation keeps
`outcome_unknown:true`), an oversized event is dropped and counted (`events_invalid`). Should an over-long line
reach the client anyway, it is discarded up to its newline and the call it belonged to fails at once - the
connection is never dropped for it (a drop would restart the sidecar and log in again, in a loop). The sidecar
always emits ASCII (`\uXXXX` escapes). Batch arrays are not supported.

| Kind | Shape |
|---|---|
| Request (C++ → sidecar) | `{"jsonrpc":"2.0","id":<int\|string>,"method":"order.place","params":{...}}` |
| Success response | `{"jsonrpc":"2.0","id":<same>,"result":{...}}` |
| Error response | `{"jsonrpc":"2.0","id":<same\|null>,"error":{"code":-32011,"message":"...","data":{...}}}` |
| Server-push event | `{"jsonrpc":"2.0","method":"evt.tick","params":{...}}` — **no `id`** |

`id` is mandatory on requests (a request without `id` gets `INVALID_REQUEST`). `params` must be an object
(or omitted). Responses may arrive **out of order** across lanes (match on `id`):

| Lane (one worker thread each, FIFO inside a lane) | Methods |
|---|---|
| inline (reader thread) | `sys.*` — always answered immediately, even while the SDK is busy |
| `order` | `order.place`, `order.cancel`, `order.sync`, `stock.reserve` |
| `quote` | `quote.subscribe`, `quote.unsubscribe`, `quote.snapshots` |
| `query` | `session.*`, `contract.*`, `account.*` |
| `control` (fake only) | `fake.*` |

## 3. Methods

All methods except `sys.*` and `session.open` take `session_id`.

### sys.*
| Method | Params | Result |
|---|---|---|
| `sys.hello` | `token` (first call only), `client` (free text), `protocol_version` | `protocol_version`, `sidecar_version`, `tier`, `pid`, `python`, `transport`, `sdk{name,loaded,version}`, `methods[]`, `events[]`, `max_line_bytes`, `server_time_ns`, `client` |
| `sys.ping` | `nonce` (any) | `pong:true`, `nonce`, `server_time_ns`, `monotonic_ns`, `stats{requests,events_sent,events_dropped,events_invalid,errors,queue_depth,sessions}` |
| `sys.shutdown` | — | `{ok:true}` then graceful logout + exit 0 |

### session.*
| Method | Params | Result |
|---|---|---|
| `session.open` | `api_key`, `secret_key`, `simulation` (bool, must match tier), live: `ca_path`, `ca_passwd`, opt. `person_id`; opt. `fetch_contracts` (default true), `contracts_timeout_ms`, `subscribe_trade` (default true); opt. `force` (bool), `expect_login_id` (int) | `session_id`, `reused`, `relogin`, `login_id`, `simulation`, `accounts[]`, `stock_account`, `us_account` |
| `session.close` | `session_id` | `{ok, session_id}` (logout) |
| `session.usage` | `session_id` | `connections`, `bytes`, `limit_bytes`, `remaining_bytes` (`api.usage()`) |
| `session.ca_expiry` | `session_id`, opt. `person_id` | `expires_at` (ISO-8601) |

`session_id = lowercase hex sha256( utf8(api_key) ‖ "|" ‖ ("1" if simulation else "0") )`. Opening the same
key/mode again returns the existing session with `reused:true` (no second login). Max sessions per process:
`--max-sessions` (default 4). Secrets are never logged or echoed.

**Forced re-login (M3 P1-3).** `force:true` logs a cached session out and in again even while it is SHARED (TW +
US brokers of one key): this is how a broker recovers a dead login. With `expect_login_id` the re-login only
happens while the session's current `login_id` (a per-process counter, returned by every `session.open`) still
equals it - otherwise the fresh session is reused (`reused:true`), so two brokers recovering the same dead login
cause exactly ONE new login. A re-login emits `evt.session` `kind:"relogin"` with the new `login_id` (the other
broker re-subscribes its quote streams: they died with the old login).

### contract.*
| Method | Params | Result |
|---|---|---|
| `contract.fetch` | `session_id`, opt. `timeout_ms` | `{ok, status}` (`fetch_contracts(contract_download=True)`) |
| `contract.get` | `session_id`, `code` | `contract` (v1 `Stock`: code, name, exchange, reference, limit_up, limit_down, update_date, …) |
| `contract.info` | `session_id`, `code` | `stock_info` (v2 `StockInfo`: incl. `disposition_*`, margin/short fields, `trading_suspended`) |

### quote.*
| Method | Params | Result |
|---|---|---|
| `quote.subscribe` | `session_id`, `code`, `quote_type` `tick`\|`bidask` (default tick), `intraday_odd` (bool) | `{ok, code, quote_type, intraday_odd}`; events follow as `evt.tick` / `evt.bidask` (QuoteVersion v1) |
| `quote.unsubscribe` | same | same |
| `quote.snapshots` | `session_id`, `codes[]` (≤ 500), opt. `timeout_ms`, `region`, `skip_missing` (bool: unknown contracts are listed instead of failing the batch) | `snapshots[]` (prices as strings); with `skip_missing`: `missing[]` |

### order.* / stock.reserve
| Method | Params | Result |
|---|---|---|
| `order.place` | `session_id`, `code`, `action` `Buy`\|`Sell`, **required** `price_type` `LMT`\|`MKT`, **required** `time_in_force` `ROD`\|`IOC`\|`FOK`, **required** `order_lot` `Common`\|`Odd`\|`IntradayOdd`\|`Fixing`, **required** `order_cond` `Cash`\|`MarginTrading`\|`ShortSelling`, `price` (decimal **string**; `"0"` allowed for MKT only), `quantity` (int ≥ 1; **lots** for `Common`/`Fixing`: ≤ **499**; **shares** for `Odd`/`IntradayOdd`: ≤ **999**), opt. `daytrade_short` (false), `custom_field` (1–6 ASCII alnum), `timeout_ms` | trade: `order_id`, `seqno`, `ordno`, `status` (verbatim), `status_code`, `msg`, `order_quantity`, `deal_quantity`, `cancel_quantity`, `trade{contract,order,status}` |
| `order.cancel` | `session_id`, `order_id`, opt. `timeout_ms` | trade (as above) |
| `order.sync` | `session_id` | `trades[]` (`update_status` + `list_trades`; each `trade{}` is SLIM - see below) |
| `stock.reserve` | `session_id`, `code`, `share` (int) | `response` (`ReserveStockResponse` verbatim: `response{status,info}`, `error`) |

**Slim trades (M3 P1-2).** `trade{}` in every order.* result carries only the fields the C++ brokers consume:
`contract{code,exchange,security_type,currency}`, `order{id,seqno,ordno,action,price,quantity,price_type,
order_type,time_in_force,order_lot,order_cond,custom_field,account{account_id,account_type,broker_id}}`,
`status{id,status,status_code,msg,order_quantity,deal_quantity,cancel_quantity,avg_price,modified_price,
order_datetime,deals[{seq,price,quantity,ts}]}` - never a full Contract dump.

The price string is handed to `StockOrder(price=<str>)` unchanged (the SDK converts it to `Decimal`) — no
binary float ever touches an order price. The sidecar never fills in a default for `price_type`,
`time_in_force`, `order_lot` or `order_cond` (a missing one is `INVALID_PARAMS`): a silent `Common` default
would turn a 50-share odd-lot intent into a 50-**lot** order. `MKP` (futures range-market) is rejected.
**Quantity caps (last line of defence against a unit mix-up):** `Common` / `Fixing` quantity > 499 lots or
`Odd` / `IntradayOdd` quantity > 999 shares is `INVALID_PARAMS` and never reaches the SDK.

**Mutations never retry, and their outcome is UNKNOWN by default.** For `order.place`, `order.cancel` and
`stock.reserve` every error carries `data.retryable: false` and an explicit `data.outcome_unknown`:

* `true` is the **default** for every SDK exception (timeouts, dropped connections, generic `ShioajiError`,
  `ValueError`, anything unrecognised) and for internal sidecar errors — the request may have reached the
  exchange, so the C++ side must reconcile with `order.sync` and must never re-send blindly. Shioaji's
  `OrderOutcomeUnknownError` (HTTP 409) is **always** `true`.
* `false` only when the request provably never left: an exception whose class (or MRO) is one of the
  "definitely not sent" classes `SystemMaintenance`, `CaError`/`CaExpiredError`, `AccountNotSignError`,
  `AccountNotProvideError`, `RateLimitError`, `TooManyRequestsError`, `MarketDataQueryUsageLimitError`,
  `AuthError`, `TokenError`, `ShioajiValueError`, `ShioajiTypeError`, `BadRequestError`, `ValidationError`
  (the same set `backend/brokers/shioaji_common.classify_place_order_exception` treats as not sent), a
  structured `status_code == 429`, or a sidecar-side refusal raised before any SDK call (`INVALID_PARAMS`,
  `SESSION_NOT_FOUND`, `CONTRACT_NOT_FOUND`, `ORDER_NOT_FOUND`, `ACCOUNT_NOT_FOUND`, `SDK_UNAVAILABLE`,
  `SHUTTING_DOWN`).

### account.*
| Method | Params | Result |
|---|---|---|
| `account.positions` | `session_id`, opt. `unit` `Common`\|`Share` | `positions[]` |
| `account.balance` | `session_id` | `balance{acc_balance, date, errmsg}` |
| `account.settlements` | `session_id` | `settlements[]` (`date`, `amount`, `T`), or `settlements: null` when the SDK answered None (unknown - M3 P1-5; never `[]`) |

## 4. Events (server push, no `id`)

| Event | Params |
|---|---|
| `evt.tick` | `session_id`, `code`, `intraday_odd`, **required** `simtrade` (bool), `tick{…TickSTKv1 fields; prices strings; `datetime` with `+08:00`}`, `recv_ns` |
| `evt.bidask` | `session_id`, `code`, `intraday_odd`, **required** `simtrade` (bool), `bidask{bid_price[],bid_volume[],ask_price[],ask_volume[],datetime,…}`, `recv_ns` |
| `evt.order` | `session_id`, `state` (raw, e.g. `SORDER`), `state_name` (`StockOrder`), `event{operation{op_type,op_code,op_msg},order,status,contract}` |
| `evt.trades` | `session_id`, `state` (`SDEAL`), `state_name` (`StockDeal`), `event{trade_id,seqno,ordno,exchange_seq,action,code,price,quantity,ts,…}` |
| `evt.session` | `kind`: `opened` (`login_id`) \| `relogin` (`login_id`) \| `closed` \| `sdk_event` (`resp_code`,`event_code`,`info`,`event`) \| `session_down` \| `sidecar_exit` (`reason`); `session_id` when applicable |
| `evt.log` | `level`, `message`, `ts_ns` |

Back-pressure: `evt.tick`, `evt.bidask` and `evt.log` are dropped (counted in `sys.ping` →
`stats.events_dropped`) when more than 50 000 messages are queued; order/trade/session events are never dropped.

`simtrade` (TWSE pre-open trial matching, 試撮) is a **required top-level boolean** on `evt.tick` /
`evt.bidask`: the sidecar copies the SDK quote's own flag and **drops** (counts in `stats.events_invalid`) an
SDK quote without a usable boolean flag instead of guessing. The C++ quote board rejects `simtrade: true` and
also rejects an update whose flag is missing — a missing flag is never treated as a real trade.

## 5. Errors

| Code | Name | Meaning |
|---|---|---|
| -32700 | PARSE_ERROR | line is not valid JSON (`id` null) |
| -32600 | INVALID_REQUEST | not a JSON-RPC 2.0 request object / batch / line too long |
| -32601 | METHOD_NOT_FOUND | unknown method |
| -32602 | INVALID_PARAMS | missing/invalid parameter (incl. JSON float where a decimal string is required, quantity caps); inside a mutation `data{retryable:false, outcome_unknown:false}` |
| -32603 | INTERNAL_ERROR | sidecar bug; `data.exc_type` / `data.exc_module` (+ `outcome_unknown:true`, `retryable:false` inside a mutation) |
| -32000 | SDK_ERROR | Shioaji raised; `data.exc_type` (verbatim class name), `data.exc_module`, `data.exc_mro` (class names, leaf first), opt. `data.status_code` (structured int only), `data.retryable`, `data.outcome_unknown` (mutation: true unless a not-sent class, see §3) |
| -32001 | UNAUTHORIZED | missing / wrong / already-used token |
| -32002 | HELLO_REQUIRED | first request was not `sys.hello` |
| -32003 | SHUTTING_DOWN | request received during shutdown |
| -32004 | SDK_UNAVAILABLE | `import shioaji` failed or SDK lacks the API (v2 contracts) |
| -32005 | SDK_TIMEOUT | Shioaji raised a `TimeoutError` subclass (`data.exc_type`, `data.exc_mro`; read-only call: `retryable:true`; mutation: `retryable:false`, `outcome_unknown:true`) |
| -32010 | TIER_MISMATCH | `simulation` flag does not match `--tier` |
| -32011 | SESSION_NOT_FOUND | unknown `session_id` |
| -32012 | SESSION_LIMIT | `--max-sessions` reached |
| -32013 | CA_ACTIVATION_FAILED | `activate_ca` returned False |
| -32020 | CONTRACT_NOT_FOUND | code not in contracts |
| -32021 | ORDER_NOT_FOUND | `order_id` not in `list_trades()` (after `update_status`) |
| -32022 | ACCOUNT_NOT_FOUND | session has no stock account |
| -32040 | FAULT_INJECTED | reserved for fake fault injection |

## 6. Example

```
→ {"jsonrpc":"2.0","id":1,"method":"sys.hello","params":{"token":"9f…","client":"gridtrader-cpp/0.0.1"}}
← {"jsonrpc":"2.0","id":1,"result":{"protocol_version":"1.0","tier":"sim",...}}
→ {"jsonrpc":"2.0","id":2,"method":"session.open","params":{"api_key":"…","secret_key":"…","simulation":true}}
← {"jsonrpc":"2.0","method":"evt.session","params":{"session_id":"3c1d…","kind":"opened","simulation":true}}
← {"jsonrpc":"2.0","id":2,"result":{"session_id":"3c1d…","reused":false,...}}
→ {"jsonrpc":"2.0","id":3,"method":"order.place","params":{"session_id":"3c1d…","code":"2330","action":"Buy","price_type":"LMT","time_in_force":"ROD","order_lot":"Common","order_cond":"Cash","price":"2255","quantity":1}}
← {"jsonrpc":"2.0","id":3,"result":{"order_id":"a1b2…","status":"PendingSubmit",...}}
← {"jsonrpc":"2.0","method":"evt.order","params":{"state":"SORDER","state_name":"StockOrder","event":{"operation":{"op_type":"New","op_code":"00",...}}}}
← {"jsonrpc":"2.0","method":"evt.trades","params":{"state":"SDEAL","state_name":"StockDeal","event":{"price":"2255","quantity":1,...}}}
```

## 7. Versioning

`protocol_version` is `MAJOR.MINOR`. Additive fields/methods bump MINOR; anything a v1.0 client could
misinterpret bumps MAJOR. The C++ client must refuse a different MAJOR in the `sys.hello` result
(`gt::core::kSidecarProtocolVersion` in `backend_cpp/src/core/version.hpp`).

v1.0 is still pre-release (no client has shipped); the M1 hardening below amended v1.0 in place
(sidecar `0.2.0-m1`): required `price_type`/`time_in_force`/`order_lot`/`order_cond`, `MKP` rejected,
`outcome_unknown` + `retryable:false` on mutations, `exc_mro`, plain fixed-point decimals, `null` for
non-finite numbers, generic sequences in `to_wire`. The M1 red-team fixes amended it again (sidecar
`0.3.0-m2`): mutation errors are `outcome_unknown:true` by default (false only for proven not-sent classes /
pre-SDK refusals), quantity caps (≤ 499 lots, ≤ 999 odd-lot shares), explicit `+08:00` on naive SDK
datetimes, required top-level `simtrade` on quote events, `stats.events_invalid`, `data.status_code`. From the
first shipped C++ client on, the rules above apply.

## 8. Fake sidecar controls (`fake_sidecar.py` only)

Same CLI as `sidecar.py` plus `--scenario <order_mode>`. Test-only methods (lane `control`, never stalled):

| Method | Params | Effect |
|---|---|---|
| `fake.configure` | `order_mode`, `cancel_mode` (`ok`\|`sdk_timeout`\|`sdk_disconnect`\|`sdk_error`\|`sdk_maintenance`), `partial_fills[]`, `tick_interval_ms`, `tick_count` (0 = unlimited), `reject_msg` | returns `config` |
| `fake.inject` | `fault`: `disconnect` (drops the socket ⇒ sidecar exits), `stall` + `count` (next N non-`fake.*` requests get no reply ⇒ client timeout), `session_down`, `sdk_event`, `push_tick` + `session_id`,`code`,`close`, opt. `simtrade` | `{ok, fault}` |
| `fake.state` | — | config, pending stalls, per-session subscriptions and order statuses |

`order_mode`: `fill` (PendingSubmit → evt.order Submitted → evt.trades full), `partial` (two deals ⇒
PartFilled → Filled; split from `partial_fills`), `partial_stay` (first deal only, stays PartFilled),
`reject` (status `Failed`, `op_code` 88), `inactive` (status `Inactive`), `no_fill` (Submitted forever, cancellable),
`timeout` (no response), `sdk_error` (`SDK_ERROR`, generic `ShioajiError`), `sdk_timeout` (`SDK_TIMEOUT`,
`ShioajiTimeoutError`), `sdk_disconnect` (`SDK_ERROR`, `ShioajiConnectionError`), `sdk_outcome_unknown`
(`SDK_ERROR`, `OrderOutcomeUnknownError`) — all four `outcome_unknown:true`; `sdk_maintenance`
(`SystemMaintenance`), `sdk_ca_expired` (`CaExpiredError`), `sdk_not_signed` (`AccountNotSignError`) —
`outcome_unknown:false`; every mode has `retryable:false`. The faults are raised as real exception classes
through the production `call_sdk(mutation=True)` mapping. Quote events carry `simtrade:false` and `+08:00`
datetimes. Contracts: 2330, 2317, 0050, 6488.
