"""FastAPI entry point serving the REST API, WebSocket live updates, and built PWA frontend."""

from __future__ import annotations

import asyncio
import csv
import hashlib
import hmac
import io
import logging
import math
import os
import re
import secrets
import threading
import time
from collections import deque
from concurrent.futures import ThreadPoolExecutor, wait as cf_wait
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any, Literal, Optional

from fastapi import Body, FastAPI, HTTPException, Query, Request, WebSocket, WebSocketDisconnect
from fastapi.exceptions import RequestValidationError
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse, JSONResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles
from pydantic import Field, ValidationError

from .brokers.free_market_data import VALID_RANGE_KEYS
from .brokers.paper import MarketDataProvider
from .database import (
    ACCOUNT_IDS,
    CorruptRowError,
    DEFAULT_ACCOUNT_LABELS,
    Database,
    LIVE_ACCOUNT_IDS,
    PAPER_ACCOUNT_IDS,
    SIMULATION_ACCOUNT_IDS,
    account_currency,
    account_market,
    is_pools_unconfirmed,
)
from .engine.account_manager import AccountManager
from .engine.order_review import ReviewConflict
from .engine import spot_receipt
from .engine.strategy_engine import (
    MutationCancelledError,
    StrategyEngine,
    check_mutation_cancelled,
    run_with_mutation_context,
)
from .models import (
    AppSettings,
    BrokerType,
    CreateBotRequest,
    CreateCustomETFRequest,
    PoolAllocation,
    PoolPatchRequest,
    PreviewBotRequest,
    SYMBOL_RE,
    SpotOrderRequest,
    StrictModel,
    TradeCustomETFRequest,
    UpdateBotRequest,
    UpdateCustomETFRequest,
)
from .notifier import (
    esc,
    format_event_telegram_html,
    send_telegram_message,
    send_telegram_message_detailed,
)
from .secrets_store import SecretsDecryptError

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
# P1-20: Silence httpx/httpcore INFO logs so Telegram Bot Token URLs are NEVER written to logs!
logging.getLogger("httpx").setLevel(logging.WARNING)
logging.getLogger("httpcore").setLevel(logging.WARNING)
logger = logging.getLogger("gridtrader")

_PIN_FAIL_WINDOW_SEC = 300.0
_PIN_MAX_FAILS = 8
_PIN_GLOBAL_MAX_FAILS = 30
_PIN_LONG_WINDOW_SEC = 3600.0
_PIN_GLOBAL_LONG_MAX_FAILS = 60
_pin_rate_lock = threading.Lock()
_pin_failures: dict[str, deque[float]] = {}
_global_pin_failures: deque[float] = deque()
_global_pin_failures_1h: deque[float] = deque()
_ws_tickets: dict[str, float] = {}

# P1-5 / P1-18 / P2-8 / P2-9:
# 1) Process-local short-lived cache for PBKDF2 fast path.
# 2) Persistent HMAC-signed device session (`X-Session-Token` / `gt_session` cookie) stored in global config DB,
#    bound to `settings.access_pin_hash` so PIN change/clear instantly revokes all sessions while valid owner
#    devices survive server restarts, >30m idle, AND distributed PIN brute-force floods!
_PIN_CACHE_KEY = secrets.token_bytes(32)
_PIN_CACHE_TTL_SEC = 1800.0
_pin_verify_cache: dict[tuple[str, str], float] = {}
_MIN_PIN_LENGTH = 8
_SESSION_TTL_SEC = 30 * 86400
_session_key_lock = threading.Lock()

_ALLOWED_ORIGIN_RE = re.compile(
    r"^(https?://(localhost|127\.0\.0\.1)(:\d+)?|capacitor://localhost)$",
    re.IGNORECASE,
)

_DEFAULT_ALLOWED_HOSTS = {"localhost", "127.0.0.1", "::1", "[::1]", "testserver"}


def _is_allowed_host(host_header: str) -> bool:
    """P2-2: Defend against DNS rebinding on both GET and mutating /api/* endpoints."""
    raw = (host_header or "").strip().lower()
    if not raw:
        return True  # internal ASGI calls without Host
    # Strip optional :port (handling IPv6 brackets)
    if raw.startswith("["):
        end = raw.find("]")
        hostname = raw[: end + 1] if end != -1 else raw
    else:
        hostname = raw.split(":", 1)[0]
    if hostname in _DEFAULT_ALLOWED_HOSTS or hostname.endswith(".trycloudflare.com"):
        return True
    extra = (os.environ.get("GRIDTRADER_ALLOWED_HOSTS") or "").strip()
    if extra:
        allowed_extra = {h.strip().lower() for h in extra.split(",") if h.strip()}
        if hostname in allowed_extra:
            return True
    return False


def _hash_pin(pin: str) -> str:
    salt = secrets.token_hex(16)
    dk = hashlib.pbkdf2_hmac("sha256", pin.encode("utf-8"), bytes.fromhex(salt), 120_000)
    return f"pbkdf2_sha256${salt}${dk.hex()}"


def _has_pin_enabled(settings: AppSettings) -> bool:
    return bool((settings.access_pin_hash or "").strip() or (settings.access_pin or "").strip())


def _verify_pin_value(settings: AppSettings, candidate: str) -> bool:
    cand = (candidate or "").strip()
    try:
        cand_bytes = cand.encode("utf-8")
    except UnicodeEncodeError:
        return False
    stored_hash = (settings.access_pin_hash or "").strip()
    if stored_hash.startswith("pbkdf2_sha256$"):
        parts = stored_hash.split("$")
        if len(parts) == 3:
            try:
                dk = hashlib.pbkdf2_hmac(
                    "sha256", cand_bytes, bytes.fromhex(parts[1]), 120_000
                )
                return hmac.compare_digest(dk.hex().encode("utf-8"), parts[2].encode("utf-8"))
            except Exception:
                return False
    legacy_pin = (settings.access_pin or "").strip()
    if legacy_pin:
        try:
            return hmac.compare_digest(cand_bytes, legacy_pin.encode("utf-8"))
        except UnicodeEncodeError:
            return False
    return True


def _seed_pin_cache(stored_hash: str, raw_pin: str) -> None:
    if not stored_hash or not raw_pin:
        return
    try:
        pin_bytes = raw_pin.encode("utf-8")
    except UnicodeEncodeError:
        return
    token = hmac.new(_PIN_CACHE_KEY, pin_bytes, hashlib.sha256).hexdigest()
    if len(_pin_verify_cache) > 64:
        _pin_verify_cache.clear()
    _pin_verify_cache[(stored_hash, token)] = time.monotonic() + _PIN_CACHE_TTL_SEC


def _is_pin_cached_valid(settings: AppSettings, candidate: str) -> bool:
    cand = (candidate or "").strip()
    stored_hash = (settings.access_pin_hash or "").strip()
    if not cand or not stored_hash:
        return False
    try:
        cand_bytes = cand.encode("utf-8")
    except UnicodeEncodeError:
        return False
    token = hmac.new(_PIN_CACHE_KEY, cand_bytes, hashlib.sha256).hexdigest()
    cache_key = (stored_hash, token)
    now = time.monotonic()
    exp = _pin_verify_cache.get(cache_key)
    if exp is not None and exp > now:
        _pin_verify_cache[cache_key] = now + _PIN_CACHE_TTL_SEC
        return True
    return False


def _verify_pin_value_cached(settings: AppSettings, candidate: str) -> bool:
    cand = (candidate or "").strip()
    stored_hash = (settings.access_pin_hash or "").strip()
    if not stored_hash:
        return _verify_pin_value(settings, cand)
    if _is_pin_cached_valid(settings, cand):
        return True
    ok = _verify_pin_value(settings, cand)
    if ok:
        _seed_pin_cache(stored_hash, cand)
    return ok


_session_key_cache: dict[str, bytes] = {}


def _get_session_signing_key() -> bytes:
    """P2-8 / P2-1: Persistent 32-byte HMAC signing key cached in RAM per config DB path (ZERO SQLite I/O on event loop!)."""
    gdb = _global_db()
    cache_key = str(getattr(gdb, "config_db_path", gdb.db_path))
    with _session_key_lock:
        cached = _session_key_cache.get(cache_key)
        if cached is not None:
            return cached
        raw = (gdb.get_config_kv("session_signing_key") or "").strip()
        if raw and len(raw) == 64:
            try:
                key_bytes = bytes.fromhex(raw)
                _session_key_cache[cache_key] = key_bytes
                return key_bytes
            except ValueError:
                pass
        fresh = secrets.token_hex(32)
        gdb.set_config_kv("session_signing_key", fresh)
        key_bytes = bytes.fromhex(fresh)
        _session_key_cache[cache_key] = key_bytes
        return key_bytes


def _pin_session_binding(settings: AppSettings) -> str:
    return (settings.access_pin_hash or settings.access_pin or "").strip()


def _issue_device_session(settings: AppSettings) -> Optional[str]:
    """P2-8: Issue a persistent 30-day HMAC device session bound to current access_pin_hash."""
    binding = _pin_session_binding(settings)
    if not binding:
        return None
    exp = int(time.time()) + _SESSION_TTL_SEC
    nonce = secrets.token_urlsafe(16)
    payload = f"{exp}.{nonce}"
    sig = hmac.new(
        _get_session_signing_key(),
        f"{binding}|{payload}".encode("utf-8"),
        hashlib.sha256,
    ).hexdigest()
    return f"{payload}.{sig}"


def _verify_device_session(settings: AppSettings, token: str) -> bool:
    """P2-8: Constant-time verification of persistent device session token; invalidated immediately on PIN change."""
    tok = (token or "").strip()
    binding = _pin_session_binding(settings)
    if not tok or not binding:
        return False
    parts = tok.split(".")
    if len(parts) != 3:
        return False
    exp_s, nonce, sig = parts
    if not nonce or not sig:
        return False
    try:
        exp = int(exp_s)
    except ValueError:
        return False
    if exp <= int(time.time()):
        return False
    try:
        expected = hmac.new(
            _get_session_signing_key(),
            f"{binding}|{exp_s}.{nonce}".encode("utf-8"),
            hashlib.sha256,
        ).hexdigest()
        return hmac.compare_digest(sig.encode("utf-8"), expected.encode("utf-8"))
    except UnicodeEncodeError:
        return False


def _migrate_legacy_plaintext_pin() -> None:
    """Auto-migrate any legacy plaintext access_pin in SQLite to PBKDF2 hash on startup."""
    gdb = _global_db()
    s = gdb.get_settings()
    if (s.access_pin or "").strip() and not (s.access_pin_hash or "").strip():
        raw_legacy = s.access_pin.strip()
        s.access_pin_hash = _hash_pin(raw_legacy)
        s.access_pin = ""
        gdb.save_settings(s)
        gdb.set_config_kv("access_pin_len", str(len(raw_legacy)))
        logger.info("Migrated legacy plaintext access_pin (len=%d) to PBKDF2-SHA256 hash", len(raw_legacy))


def _trust_cf_header_enabled() -> bool:
    return (os.environ.get("GRIDTRADER_TRUST_CF_HEADER") or "").strip().lower() in (
        "1",
        "true",
        "yes",
    )


def _is_direct_loopback_request(request: Request) -> bool:
    """P2-5: True ONLY for direct local loopback callers (no proxy/tunnel forwarding headers present)."""
    peer = request.client.host if request.client else ""
    if peer not in ("127.0.0.1", "::1", "localhost"):
        return False
    for hdr in ("CF-Connecting-IP", "X-Real-IP", "X-Forwarded-For", "Forwarded"):
        if (request.headers.get(hdr) or "").strip():
            return False
    return True


def _client_ip(request: Request) -> str:
    """P1-5 / P1-14 / P2-8: Never trust client-spoofable X-Forwarded-For!
    - Trust `CF-Connecting-IP` ONLY on loopback AND when explicitly opted in via `GRIDTRADER_TRUST_CF_HEADER=1`
      (Cloudflare Tunnel mode), so clients behind VPS Nginx can NEVER forge `CF-Connecting-IP`!
    - Otherwise on loopback, trust `X-Real-IP` set by Nginx `$remote_addr`.
    """
    peer = request.client.host if request.client else "unknown"
    if peer in ("127.0.0.1", "::1", "localhost"):
        if _trust_cf_header_enabled():
            cf_ip = (request.headers.get("CF-Connecting-IP") or "").strip()
            if cf_ip:
                return cf_ip
        real_ip = (request.headers.get("X-Real-IP") or "").strip()
        if real_ip:
            return real_ip
    return peer


def _prune_pin_window(dq: deque[float], now: float, window_sec: float = _PIN_FAIL_WINDOW_SEC) -> None:
    while dq and now - dq[0] > window_sec:
        dq.popleft()


def _is_pin_rate_limited(ip: str, bypass_global: bool = False) -> bool:
    with _pin_rate_lock:
        now = time.monotonic()
        dq = _pin_failures.get(ip)
        if dq:
            _prune_pin_window(dq, now)
            if len(dq) >= _PIN_MAX_FAILS:
                return True
        if bypass_global:
            return False
        _prune_pin_window(_global_pin_failures, now)
        if len(_global_pin_failures) >= _PIN_GLOBAL_MAX_FAILS:
            return True
        _prune_pin_window(_global_pin_failures_1h, now, _PIN_LONG_WINDOW_SEC)
        return len(_global_pin_failures_1h) >= _PIN_GLOBAL_LONG_MAX_FAILS


def _reserve_pin_attempt(ip: str, bypass_global: bool = False) -> Optional[float]:
    """P1-5 / P1-18 / P2-8: Atomically check AND reserve a rate-limit slot BEFORE running PBKDF2 so concurrent
    brute-force guesses CANNOT race past per-IP (8/5m), global short (30/5m), or global long (60/1h) limits!
    """
    with _pin_rate_lock:
        now = time.monotonic()
        dq = _pin_failures.get(ip)
        if dq:
            _prune_pin_window(dq, now)
            if len(dq) >= _PIN_MAX_FAILS:
                return None
        if not bypass_global:
            _prune_pin_window(_global_pin_failures, now)
            if len(_global_pin_failures) >= _PIN_GLOBAL_MAX_FAILS:
                return None
            _prune_pin_window(_global_pin_failures_1h, now, _PIN_LONG_WINDOW_SEC)
            if len(_global_pin_failures_1h) >= _PIN_GLOBAL_LONG_MAX_FAILS:
                return None

        if len(_pin_failures) > 1000:
            stale_ips = [k for k, v in _pin_failures.items() if not v or now - v[-1] > _PIN_FAIL_WINDOW_SEC]
            for k in stale_ips:
                _pin_failures.pop(k, None)

        dq = _pin_failures.setdefault(ip, deque())
        _prune_pin_window(dq, now)
        dq.append(now)
        _prune_pin_window(_global_pin_failures, now)
        _global_pin_failures.append(now)
        _prune_pin_window(_global_pin_failures_1h, now, _PIN_LONG_WINDOW_SEC)
        _global_pin_failures_1h.append(now)
        return now


def _refund_pin_attempt_on_success(ip: str, token_ts: Optional[float]) -> None:
    """P1-5: Refund ONLY this successful request's reserved token — NEVER wipe other callers' failures on the same IP!"""
    if token_ts is None:
        return
    with _pin_rate_lock:
        dq = _pin_failures.get(ip)
        if dq:
            try:
                dq.remove(token_ts)
            except ValueError:
                pass
        try:
            _global_pin_failures.remove(token_ts)
        except ValueError:
            pass
        try:
            _global_pin_failures_1h.remove(token_ts)
        except ValueError:
            pass


def _issue_ws_ticket() -> str:
    now = time.monotonic()
    for k in [tk for tk, exp in _ws_tickets.items() if exp < now]:
        _ws_tickets.pop(k, None)
    ticket = secrets.token_urlsafe(24)
    _ws_tickets[ticket] = now + 45.0
    return ticket


def _consume_ws_ticket(ticket: str) -> bool:
    if not ticket:
        return False
    exp = _ws_tickets.pop(ticket, None)
    return bool(exp is not None and exp >= time.monotonic())


ROOT_DIR = Path(__file__).resolve().parent.parent
_ENV_DB_PATH = (os.environ.get("GRIDTRADER_DB_PATH") or "").strip()
DB_PATH: str | Path = _ENV_DB_PATH if _ENV_DB_PATH else (ROOT_DIR / "data" / "grid_trader.db")
FRONTEND_DIST = ROOT_DIR / "frontend" / "dist"


class ConnectionManager:
    def __init__(self) -> None:
        self.active: set[WebSocket] = set()
        self.loop: Optional[asyncio.AbstractEventLoop] = None

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self.active.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self.active.discard(ws)

    async def broadcast(self, message: dict[str, Any]) -> None:
        dead: list[WebSocket] = []
        for ws in list(self.active):
            try:
                await ws.send_json(message)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self.active.discard(ws)

    def broadcast_threadsafe(self, message: dict[str, Any]) -> None:
        if self.loop and self.loop.is_running() and self.active:
            asyncio.run_coroutine_threadsafe(self.broadcast(message), self.loop)


ws_manager = ConnectionManager()

# P2-6 / R1-P2-7: Dedicated async Telegram notification queue with bounded outage requeue (15m TTL)
_telegram_queue: Optional[asyncio.Queue[tuple[Any, ...]]] = None
_recent_tg_dedupe: dict[str, float] = {}
_TELEGRAM_MAX_RETRY_AGE_SEC = 900.0


def _enqueue_telegram_nowait(settings: AppSettings, html_text: str) -> None:
    if not html_text or _telegram_queue is None:
        return
    if not (settings.telegram_bot_token or "").strip() or not (settings.telegram_chat_id or "").strip():
        return
    now = time.monotonic()
    # Deduplicate identical HTML alerts within a 5s window (e.g. callback + monitor overlap)
    if len(_recent_tg_dedupe) > 256:
        for k in [key for key, ts in _recent_tg_dedupe.items() if now - ts > 15.0]:
            _recent_tg_dedupe.pop(k, None)
    sig = hashlib.sha256(html_text.encode("utf-8")).hexdigest()[:24]
    prev_ts = _recent_tg_dedupe.get(sig)
    if prev_ts is not None and now - prev_ts < 5.0:
        return
    _recent_tg_dedupe[sig] = now
    try:
        _telegram_queue.put_nowait((settings, html_text, now, 0))
    except asyncio.QueueFull:
        logger.warning("Telegram notification queue full; dropping message")


def enqueue_telegram_html(settings: AppSettings, html_text: str) -> None:
    loop = ws_manager.loop
    if loop and loop.is_running():
        loop.call_soon_threadsafe(_enqueue_telegram_nowait, settings, html_text)


def _account_badge_prefix(account_id: str, account_label: Optional[str] = None) -> str:
    lbl = (account_label or "").strip() or DEFAULT_ACCOUNT_LABELS.get(account_id, account_id)
    if account_id in LIVE_ACCOUNT_IDS:
        return f"<b>【🔴 {esc(lbl)}】</b>\n"
    if account_id == "ibkr":
        return f"<b>【🟣 {esc(lbl)}】</b>\n"
    return f"<b>【{esc(lbl)}】</b>\n"


_cached_global_settings: Optional[AppSettings] = None
_global_settings_cache_version: int = 0
_cached_account_labels: dict[str, str] = {}
_cache_lock = threading.Lock()


def _get_global_settings_cache_version() -> int:
    with _cache_lock:
        return _global_settings_cache_version


def _invalidate_global_settings_cache_version() -> int:
    """P2-5: Increment cache version BEFORE mutating PIN/Telegram so any older in-flight read is rejected!"""
    global _global_settings_cache_version
    with _cache_lock:
        _global_settings_cache_version += 1
        return _global_settings_cache_version


def _bump_global_settings_cache(settings: AppSettings) -> AppSettings:
    """P2-5: Authoritatively advance cache version and install newer settings (used after PIN/Telegram saves)."""
    global _cached_global_settings, _global_settings_cache_version
    with _cache_lock:
        _global_settings_cache_version += 1
        _cached_global_settings = settings
        return settings


def _cache_global_settings(
    settings: AppSettings, expected_version: Optional[int] = None
) -> AppSettings:
    """P2-5: Cache global settings ONLY if no newer write bumped `_global_settings_cache_version` since read started!"""
    global _cached_global_settings
    with _cache_lock:
        if expected_version is not None and expected_version != _global_settings_cache_version:
            return _cached_global_settings if _cached_global_settings is not None else settings
        _cached_global_settings = settings
    return settings


def _get_cached_global_settings_fast() -> Optional[AppSettings]:
    with _cache_lock:
        return _cached_global_settings


def _cache_account_label(acct_id: str, label: str) -> str:
    clean = (label or "").strip() or DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id)
    with _cache_lock:
        _cached_account_labels[acct_id] = clean
    return clean


def _get_cached_account_label(acct_id: str) -> str:
    with _cache_lock:
        return _cached_account_labels.get(acct_id) or DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id)


def enqueue_telegram_events(
    events: list[dict[str, Any]],
    account_id: Optional[str] = None,
    account_label: Optional[str] = None,
    settings: Optional[AppSettings] = None,
) -> None:
    if not events:
        return
    eff_settings = settings
    if eff_settings is None:
        try:
            # Avoid blocking event loop if called directly from an async handler without settings
            try:
                asyncio.get_running_loop()
                on_loop = True
            except RuntimeError:
                on_loop = False
            if on_loop:
                eff_settings = _get_cached_global_settings_fast()
            if eff_settings is None:
                ver_tg = _get_global_settings_cache_version()
                eff_settings = _cache_global_settings(
                    _global_db().get_settings(), expected_version=ver_tg
                )
        except Exception:
            eff_settings = _get_cached_global_settings_fast()
            if eff_settings is None:
                return
    for ev in events:
        if isinstance(ev, dict) and ev.get("_notified"):
            continue
        if isinstance(ev, dict):
            if account_id and not ev.get("account_id"):
                ev["account_id"] = account_id
            if account_label and not ev.get("account_label"):
                ev["account_label"] = account_label
        msg = format_event_telegram_html(ev)
        if msg:
            enqueue_telegram_html(eff_settings, msg)
            if isinstance(ev, dict):
                ev["_notified"] = True


def _requeue_telegram_deferred(
    settings: AppSettings, text: str, enqueued_mono: float, retry_round: int
) -> None:
    if _monitor_shutdown or _telegram_queue is None:
        return
    if (time.monotonic() - enqueued_mono) > _TELEGRAM_MAX_RETRY_AGE_SEC:
        logger.warning("Dropping expired Telegram alert after %.0fs outage window", _TELEGRAM_MAX_RETRY_AGE_SEC)
        return
    try:
        _telegram_queue.put_nowait((settings, text, enqueued_mono, retry_round))
    except asyncio.QueueFull:
        logger.warning("Telegram retry queue full; dropping deferred message")


async def _telegram_worker(expected_gen: Optional[int] = None) -> None:
    """Drain queued Telegram messages asynchronously with bounded outage requeue (R1-P2-7) & generation guard."""
    while not _monitor_shutdown:
        if expected_gen is not None and _telegram_generation != expected_gen:
            return
        if _telegram_queue is None:
            await asyncio.sleep(0.5)
            continue
        item = await _telegram_queue.get()
        try:
            if len(item) >= 4:
                settings, text, enqueued_mono, retry_round = item[0], item[1], float(item[2]), int(item[3])
            else:
                settings, text, enqueued_mono, retry_round = item[0], item[1], time.monotonic(), 0
            ok, err_msg, retryable, retry_after = await send_telegram_message_detailed(settings, text)
            if not ok and retryable and not _monitor_shutdown:
                age_sec = time.monotonic() - enqueued_mono
                if age_sec < _TELEGRAM_MAX_RETRY_AGE_SEC:
                    next_round = retry_round + 1
                    exp = min(max(next_round - 1, 0), 4)
                    delay_sec = max(retry_after, min(5.0 * (2 ** exp), 60.0))
                    loop = ws_manager.loop
                    if loop and loop.is_running():
                        logger.info(
                            "Requeuing Telegram alert (round=%d, delay=%.1fs, age=%.0fs): %s",
                            next_round,
                            delay_sec,
                            age_sec,
                            err_msg[:120],
                        )
                        loop.call_later(
                            delay_sec,
                            _requeue_telegram_deferred,
                            settings,
                            text,
                            enqueued_mono,
                            next_round,
                        )
                else:
                    logger.warning(
                        "Dropping Telegram alert after %.0fs max retry TTL: %s",
                        age_sec,
                        err_msg[:120],
                    )
        except asyncio.CancelledError:
            raise
        except Exception:
            logger.exception("Unhandled exception inside _telegram_worker")
        finally:
            _telegram_queue.task_done()


_http_read_inflight_counts: dict[str, int] = {}
_http_write_inflight_counts: dict[str, int] = {}
_inflight_idem_keys: set[tuple[str, str]] = set()
_read_coalesce_futs: dict[tuple[str, str], asyncio.Future[Any]] = {}
_account_mutation_versions: dict[str, int] = {}
_meta_inflight_count: int = 0
_http_inflight_lock = threading.Lock()


def _bump_account_mutation_version(acct_id: Optional[str] = None) -> None:
    """P2-1 (Round 5) / R2 P3-9: Increment per-account mutation generation & clear pre-mutation
    coalesced read entries across `/api/dashboard`, `global_live_summary`, `GET /api/accounts`,
    and `AccountManager._summary_inflight` so any refresh requested after a save/kill-switch
    NEVER merges onto an older in-flight read!
    """
    with _http_inflight_lock:
        targets = ACCOUNT_IDS if acct_id is None else (acct_id,)
        live_affected = acct_id is None or acct_id in LIVE_ACCOUNT_IDS
        for aid in targets:
            _account_mutation_versions[aid] = _account_mutation_versions.get(aid, 0) + 1
            stale_keys = [k for k in _read_coalesce_futs if k[0] == aid]
            for sk in stale_keys:
                _read_coalesce_futs.pop(sk, None)
        if live_affected:
            _live_summary_coalesce.clear()
        _accounts_list_coalesce.clear()
    # Bump AccountManager summary versions outside `_http_inflight_lock` (prevents lock inversion)
    am_ref = globals().get("account_manager")
    if am_ref is not None and hasattr(am_ref, "bump_summary_version"):
        try:
            am_ref.bump_summary_version(acct_id)
        except Exception:
            pass


def _on_engine_ws_event(payload: dict[str, Any]) -> None:
    if isinstance(payload, dict):
        aid = payload.get("account_id")
        if isinstance(aid, str) and aid:
            _bump_account_mutation_version(aid)
    ws_manager.broadcast_threadsafe(payload)


account_manager = AccountManager(
    db_path=DB_PATH,
    on_event=_on_engine_ws_event,
    on_notify_events=enqueue_telegram_events,
    enable_live_yahoo=True,
    cache_ttl_sec=60,
)
_initial_acct = account_manager.get_active_account()
db = _initial_acct.db
market_data = _initial_acct.market_data
engine = _initial_acct.engine


def _sync_active_globals() -> None:
    """Keep module-level `db`, `market_data`, `engine` pointing to the active foreground account."""
    global db, market_data, engine
    active = account_manager.get_active_account()
    db = active.db
    market_data = active.market_data
    engine = active.engine


def _is_monkeypatched_single_engine() -> bool:
    """P2-8: Race-free check via immutable `account_manager._engine_set` (ZERO torn-read window!)."""
    return engine not in account_manager._engine_set


def _global_db() -> Database:
    """Global config DB (PIN, session signing key, Telegram channel, active_account_id)."""
    if _is_monkeypatched_single_engine():
        return db
    return account_manager.config_db


def _resolve_account(
    request: Optional[Request] = None,
    require_header_for_mutation: bool = True,
) -> tuple[Database, StrategyEngine, MarketDataProvider]:
    """Resolve the target isolated account from `X-Account-Id` header (cross-tab safe).
    - P1-4: In multi-account mode, mutating account-scoped requests (POST/PUT/PATCH/DELETE) MUST carry a valid
      `X-Account-Id` header (missing -> HTTP 428; empty/whitespace/unknown -> HTTP 400).
    - GET requests fall back to the active foreground account ONLY when the header is absent; empty/unknown -> HTTP 400.
    """
    has_header = request is not None and ("x-account-id" in request.headers)
    raw_header = request.headers.get("X-Account-Id") if request is not None else None
    header_id = (raw_header or "").strip()

    if _is_monkeypatched_single_engine():
        if has_header and (not header_id or header_id not in ACCOUNT_IDS):
            raise HTTPException(
                status_code=400,
                detail=f"未知或空白的帳號標頭 X-Account-Id ({raw_header!r})，有效帳號：{', '.join(ACCOUNT_IDS)}",
            )
        return db, engine, market_data

    if has_header:
        if not header_id or header_id not in ACCOUNT_IDS:
            raise HTTPException(
                status_code=400,
                detail=f"未知或空白的帳號標頭 X-Account-Id ({raw_header!r})，有效帳號：{', '.join(ACCOUNT_IDS)}",
            )
        acct = account_manager.get_account(header_id)
        return acct.db, acct.engine, acct.market_data

    if (
        require_header_for_mutation
        and request is not None
        and request.method.upper() in ("POST", "PUT", "PATCH", "DELETE")
    ):
        raise HTTPException(
            status_code=428,
            detail="多帳號寫入請求必須攜帶有效的 X-Account-Id 標頭（請重新整理頁面載入最新前端）",
        )

    acct = account_manager.get_active_account()
    return acct.db, acct.engine, acct.market_data


_last_preopen_digest_day: dict[str, Optional[str]] = {}
_last_reconcile_mono: dict[str, float] = {}
_last_mismatch_sig: dict[str, str] = {}
_last_mismatch_cash_sig: dict[str, str] = {}


def _compute_reconcile_mismatch_sig(acct_id: str, recon: dict[str, Any]) -> str:
    """R4 P3-3: Compute mismatch alert dedup key; when cash is `unverified`, reuse the previous
    cash part so flapping `settlements()` during a holdings mismatch never repeats alerts every minute!
    """
    cash_r = recon.get("cash") or {}
    if cash_r.get("status") == "unverified":
        cash_sig = _last_mismatch_cash_sig.get(acct_id, "unverified")
    else:
        cash_diff_val = (
            cash_r.get("adjusted_diff_usd")
            if cash_r.get("adjusted_diff_usd") is not None
            else cash_r.get("diff_usd")
        )
        cash_sig = str(cash_diff_val)
        _last_mismatch_cash_sig[acct_id] = cash_sig
    return f"{recon.get('mismatches')}|{cash_sig}"


def _format_reconcile_mismatch_telegram_html(
    acct_id: str, acct_label: str, recon: dict[str, Any]
) -> str:
    """R5 P3: Format periodic reconciliation mismatch Telegram alert using `adjusted_diff_usd`
    (falling back to `diff_usd` when missing) so the figure matches `recon.message` & `cash.message`!
    """
    cash_r = recon.get("cash") or {}
    alert_lines = [
        f"{_account_badge_prefix(acct_id, acct_label)}<b>[⚠️ 券商 API 定期對帳異常]</b>",
        esc(recon.get("message", "")),
    ]
    for mm in recon.get("mismatches") or []:
        alert_lines.append(
            f"• 庫存 {esc(mm['symbol'])}：本機 {mm['local_shares']} 股 vs 券商 {mm['broker_shares']} 股（差 {mm['diff_shares']:+d}）"
        )
    if cash_r.get("supported") and cash_r.get("status") == "mismatch":
        cur_sym = "NT$" if account_currency(acct_id) == "TWD" else "$"
        shown_diff = (
            cash_r.get("adjusted_diff_usd")
            if cash_r.get("adjusted_diff_usd") is not None
            else cash_r.get("diff_usd")
        )
        alert_lines.append(
            f"• 資金：券商 {cur_sym}{float(cash_r.get('broker_total_cash_usd') or 0):,.2f} vs 本機預期 {cur_sym}{float(cash_r.get('local_expected_broker_usd') or 0):,.2f}（差 {float(shown_diff or 0):+,.2f}）"
        )
    return "\n".join(alert_lines)
_monitor_tasks: dict[str, asyncio.Task[Any]] = {}
_monitor_generations: dict[str, int] = {}
_telegram_task: Optional[asyncio.Task[Any]] = None
_telegram_generation: int = 0
_watchdog_task: Optional[asyncio.Task[Any]] = None
_watchdog_resume_grace_until_mono: float = 0.0
_monitor_started_ts: dict[str, float] = {}
_monitor_heartbeats: dict[str, float] = {}
_monitor_heartbeat_mono: dict[str, float] = {}
_monitor_last_success_ts: dict[str, float] = {}
_monitor_status_code: dict[str, str] = {}
_monitor_last_errors: dict[str, str] = {}
_monitor_consecutive_failures: dict[str, int] = {}
_monitor_alert_active: dict[str, bool] = {}
_monitor_last_alert_mono: dict[str, float] = {}
_monitor_hung_alert_mono: dict[str, float] = {}
_monitor_blocked_exit_alert_mono: dict[str, float] = {}
_monitor_is_monitored_cache: dict[str, bool] = {}
_monitor_shutdown: bool = False
_MONITOR_STEP_TIMEOUT_SEC = 45.0
_MONITOR_STALE_SEC = 90.0
_MONITOR_WATCHDOG_INTERVAL_SEC = 30.0
_MONITOR_WATCHDOG_STALL_SEC = 180.0
_MONITOR_STEP_HUNG_ALERT_SEC = 180.0
_MONITOR_WEDGED_EXIT_SEC = 600.0
_MONITOR_ALERT_FAIL_THRESHOLD = 2
_MONITOR_ALERT_REPEAT_SEC = 900.0
_HTTP_STEP_TIMEOUT_SEC = 25.0
_HTTP_READ_TIMEOUT_SEC = 15.0
_QUIET_RECONCILE_INTERVAL_SEC = 1800
_HTTP_MAX_INFLIGHT_PER_ACCOUNT = 4
_HTTP_READ_MAX_QUEUED_PER_ACCOUNT = 16
_META_MAX_INFLIGHT = 4
_IDEM_KEY_RE = re.compile(r"^[A-Za-z0-9._:\-]{8,128}$")

# P0-1 / P1-1 / P1-2 / P2-3 (Round 4): Fully isolated executor tiers!
# 1) `_account_executors[acct_id]` (2 workers): background monitor loops ONLY
# 2) `_account_http_read_executors[acct_id]` (4 workers + singleflight coalescing + 16-deep queue): reads ONLY
# 3) `_account_http_write_executors[acct_id]` (4 workers + deadline/idempotency/handoff): mutations/orders/cancels ONLY
# 4) `_auth_executor` (4 workers): PIN verification & global config reads ONLY
# 5) `_health_executor` (2 workers): `/api/health` probes ONLY (NEVER competes with PIN auth!)
# 6) `_meta_executor` (4 workers): `GET /api/accounts` parallel summary
# 7) `_live_summary_executor` (2 workers + asyncio singleflight coalescing): `global_live_summary` ONLY (isolated from `_run_meta` & slow sim DBs!)
# 8) `_kill_executor` (4 workers): STRICTLY reserved for `/api/kill-switch` & `/api/accounts/kill-all`!
_executors_lock = threading.Lock()
_account_executors: dict[str, ThreadPoolExecutor] = {}
_account_http_read_executors: dict[str, ThreadPoolExecutor] = {}
_account_http_write_executors: dict[str, ThreadPoolExecutor] = {}
_auth_executor: Optional[ThreadPoolExecutor] = None
_health_executor: Optional[ThreadPoolExecutor] = None
_meta_executor: Optional[ThreadPoolExecutor] = None
_live_summary_executor: Optional[ThreadPoolExecutor] = None
_valuation_executor: Optional[ThreadPoolExecutor] = None
_valuation_inflight: set[str] = set()
_valuation_inflight_lock = threading.Lock()
_live_summary_coalesce: dict[tuple[Any, ...], asyncio.Future] = {}
_accounts_list_coalesce: dict[tuple[Any, ...], asyncio.Future] = {}
_kill_executor: Optional[ThreadPoolExecutor] = None
_monitor_inflight_events: dict[tuple[str, str], threading.Event] = {}
_monitor_inflight_started: dict[tuple[str, str], tuple[float, str]] = {}
_monitor_inflight_lock = threading.Lock()


def _touch_monitor_heartbeat(acct_id: str) -> None:
    """Update BOTH wall-clock and monotonic monitor heartbeats (R1-P2-3)."""
    _monitor_heartbeats[acct_id] = time.time()
    _monitor_heartbeat_mono[acct_id] = time.monotonic()


def _get_account_executor(acct_id: str) -> ThreadPoolExecutor:
    with _executors_lock:
        ex = _account_executors.get(acct_id)
        if ex is None or getattr(ex, "_shutdown", False):
            ex = ThreadPoolExecutor(max_workers=2, thread_name_prefix=f"mon-{acct_id}")
            _account_executors[acct_id] = ex
        return ex


def _get_account_http_read_executor(acct_id: str) -> ThreadPoolExecutor:
    with _executors_lock:
        ex = _account_http_read_executors.get(acct_id)
        if ex is None or getattr(ex, "_shutdown", False):
            ex = ThreadPoolExecutor(
                max_workers=_HTTP_MAX_INFLIGHT_PER_ACCOUNT,
                thread_name_prefix=f"httpr-{acct_id}",
            )
            _account_http_read_executors[acct_id] = ex
        return ex


def _get_account_http_write_executor(acct_id: str) -> ThreadPoolExecutor:
    with _executors_lock:
        ex = _account_http_write_executors.get(acct_id)
        if ex is None or getattr(ex, "_shutdown", False):
            ex = ThreadPoolExecutor(
                max_workers=_HTTP_MAX_INFLIGHT_PER_ACCOUNT,
                thread_name_prefix=f"httpw-{acct_id}",
            )
            _account_http_write_executors[acct_id] = ex
        return ex


def _get_auth_executor() -> ThreadPoolExecutor:
    global _auth_executor
    with _executors_lock:
        if _auth_executor is None or getattr(_auth_executor, "_shutdown", False):
            _auth_executor = ThreadPoolExecutor(max_workers=4, thread_name_prefix="auth-db")
        return _auth_executor


def _get_health_executor() -> ThreadPoolExecutor:
    global _health_executor
    with _executors_lock:
        if _health_executor is None or getattr(_health_executor, "_shutdown", False):
            _health_executor = ThreadPoolExecutor(max_workers=2, thread_name_prefix="health-probe")
        return _health_executor


def _get_meta_executor() -> ThreadPoolExecutor:
    global _meta_executor
    with _executors_lock:
        if _meta_executor is None or getattr(_meta_executor, "_shutdown", False):
            _meta_executor = ThreadPoolExecutor(max_workers=_META_MAX_INFLIGHT, thread_name_prefix="meta-accts")
        return _meta_executor


def _get_live_summary_executor() -> ThreadPoolExecutor:
    global _live_summary_executor
    with _executors_lock:
        if _live_summary_executor is None or getattr(_live_summary_executor, "_shutdown", False):
            _live_summary_executor = ThreadPoolExecutor(max_workers=2, thread_name_prefix="live-sum")
        return _live_summary_executor


def _get_valuation_executor() -> ThreadPoolExecutor:
    """R2 P2-2: Dedicated background executor for lock-free held-symbol Yahoo/FX valuation refreshes."""
    global _valuation_executor
    with _executors_lock:
        if _valuation_executor is None or getattr(_valuation_executor, "_shutdown", False):
            _valuation_executor = ThreadPoolExecutor(max_workers=2, thread_name_prefix="val-refresh")
        return _valuation_executor


def _schedule_held_valuation_refresh(acct_id: str, acct_engine: StrategyEngine) -> None:
    """R2 P2-2: Fire-and-forget lock-free held-symbol quote & FX refresh (at most 1 in-flight per account).
    NEVER acquires `_engine_lock` and NEVER blocks `_account_monitor_loop` or trading ticks!
    """
    if acct_engine.broker.broker_type in PAPER_ACCOUNT_IDS:
        return
    with _valuation_inflight_lock:
        if acct_id in _valuation_inflight:
            return
        _valuation_inflight.add(acct_id)

    def _run_refresh() -> None:
        try:
            acct_engine.refresh_held_valuation_quotes_unlocked()
        except Exception:
            logger.debug("Background held valuation refresh error [%s]", acct_id, exc_info=True)
        finally:
            with _valuation_inflight_lock:
                _valuation_inflight.discard(acct_id)

    try:
        _get_valuation_executor().submit(_run_refresh)
    except Exception:
        with _valuation_inflight_lock:
            _valuation_inflight.discard(acct_id)


def _get_kill_executor() -> ThreadPoolExecutor:
    global _kill_executor
    with _executors_lock:
        if _kill_executor is None or getattr(_kill_executor, "_shutdown", False):
            _kill_executor = ThreadPoolExecutor(max_workers=4, thread_name_prefix="kill-guard")
        return _kill_executor


def _reset_monitor_executors() -> None:
    """Cleanly shutdown & clear all isolated executors and in-flight trackers."""
    global _kill_executor, _auth_executor, _health_executor, _meta_executor, _live_summary_executor, _valuation_executor, _meta_inflight_count
    with _executors_lock:
        for pool_map in (
            _account_executors,
            _account_http_read_executors,
            _account_http_write_executors,
        ):
            for ex in pool_map.values():
                try:
                    ex.shutdown(wait=False)
                except Exception:
                    pass
            pool_map.clear()
        for attr_name in (
            "_kill_executor",
            "_auth_executor",
            "_health_executor",
            "_meta_executor",
            "_live_summary_executor",
            "_valuation_executor",
        ):
            ex = globals().get(attr_name)
            if ex is not None:
                try:
                    ex.shutdown(wait=False)
                except Exception:
                    pass
                globals()[attr_name] = None
    with _monitor_inflight_lock:
        _monitor_inflight_events.clear()
        _monitor_inflight_started.clear()
    with _valuation_inflight_lock:
        _valuation_inflight.clear()
    with _http_inflight_lock:
        _http_read_inflight_counts.clear()
        _http_write_inflight_counts.clear()
        _inflight_idem_keys.clear()
        _read_coalesce_futs.clear()
        _live_summary_coalesce.clear()
        _accounts_list_coalesce.clear()
        _account_mutation_versions.clear()
        _meta_inflight_count = 0
    _monitor_is_monitored_cache.clear()


def _require_idempotency_key(
    request: Request, body_key: Optional[str] = None
) -> str:
    """P0-1 (Round 4): Require a client-generated idempotency key on every order & bot-creation HTTP request."""
    raw = (request.headers.get("X-Idempotency-Key") or body_key or "").strip()
    if not raw:
        raise HTTPException(
            status_code=428,
            detail="下單、建單、提領與人工補登成交必須攜帶 X-Idempotency-Key 防重複識別碼（請重新整理頁面載入最新前端）",
        )
    if not _IDEM_KEY_RE.match(raw):
        raise HTTPException(
            status_code=400,
            detail="無效的 X-Idempotency-Key 格式（須為 8–128 碼英數字或 . _ : -）",
        )
    return raw


async def _run_auth(fn: Any, *args: Any, timeout_sec: float = 10.0) -> Any:
    """P1-1 / P2-1: Run PIN hashing/verification or global config DB read on dedicated auth executor (off event loop!)."""
    loop = asyncio.get_running_loop()
    fut = loop.run_in_executor(_get_auth_executor(), fn, *args)
    try:
        return await asyncio.wait_for(asyncio.shield(fut), timeout=timeout_sec)
    except asyncio.TimeoutError as exc:
        raise HTTPException(status_code=503, detail="系統驗證／組態讀取逾時，請稍後重試") from exc


async def _read_global_settings_offloop(timeout_sec: float = 5.0) -> AppSettings:
    """P2-1 / P2-5: Read global settings OFF the event loop with version-checked cache so stale reads NEVER
    overwrite a newer PIN rotation, and cached fallback prevents DB stalls from freezing the event loop!
    """
    ver_before = _get_global_settings_cache_version()
    try:
        s = await _run_auth(_global_db().get_settings, timeout_sec=timeout_sec)
        return _cache_global_settings(s, expected_version=ver_before)
    except Exception:
        cached = _get_cached_global_settings_fast()
        if cached is not None:
            return cached
        raise


async def _run_meta(fn: Any, *args: Any, timeout_sec: float = 10.0) -> Any:
    """P1-1 / P2-2: Run account summary listing on dedicated `_meta_executor` with 503 backpressure."""
    global _meta_inflight_count
    with _http_inflight_lock:
        if _meta_inflight_count >= _META_MAX_INFLIGHT:
            raise HTTPException(status_code=503, detail="帳號清單查詢忙碌，請稍後重試")
        _meta_inflight_count += 1

    def _runner() -> Any:
        global _meta_inflight_count
        try:
            return fn(*args)
        finally:
            with _http_inflight_lock:
                _meta_inflight_count = max(_meta_inflight_count - 1, 0)

    loop = asyncio.get_running_loop()
    fut = loop.run_in_executor(_get_meta_executor(), _runner)
    try:
        return await asyncio.wait_for(asyncio.shield(fut), timeout=timeout_sec)
    except asyncio.TimeoutError as exc:
        raise HTTPException(status_code=503, detail="帳號清單查詢逾時，請稍後重試") from exc


async def _get_global_live_summary_coalesced(
    per_account_timeout_sec: float = 2.0,
    timeout_sec: float = 5.0,
) -> dict[str, Any]:
    """P1-1 / R2 P3-9: Run live-only global net worth aggregation on dedicated `_live_summary_executor`
    with mutation-version-keyed asyncio singleflight coalescing — completely isolated from `_run_meta`
    and slow simulation DBs, AND post-mutation refreshes NEVER join pre-mutation in-flight futures!
    """
    loop = asyncio.get_running_loop()
    with _http_inflight_lock:
        live_ver_tuple = tuple(
            _account_mutation_versions.get(lid, 0) for lid in ACCOUNT_IDS if lid in LIVE_ACCOUNT_IDS
        )
        ckey = (id(loop), live_ver_tuple)
        existing = _live_summary_coalesce.get(ckey)
        if existing is not None and not existing.done():
            fut = existing
        else:
            fut = loop.run_in_executor(
                _get_live_summary_executor(),
                account_manager.get_global_live_portfolio_summary,
                per_account_timeout_sec,
            )
            _live_summary_coalesce[ckey] = fut

            def _clear_when_done(_f: asyncio.Future, _ck: tuple[Any, ...] = ckey) -> None:
                with _http_inflight_lock:
                    if _live_summary_coalesce.get(_ck) is _f:
                        _live_summary_coalesce.pop(_ck, None)

            fut.add_done_callback(_clear_when_done)

    res = await asyncio.wait_for(asyncio.shield(fut), timeout=timeout_sec)
    return dict(res)


async def _run_account_http_read(
    acct_id: str,
    fn: Any,
    *args: Any,
    coalesce_key: Optional[str] = None,
    timeout_sec: Optional[float] = None,
) -> Any:
    """P1-2 (Round 4) & P2-1 (Round 5): Run a READ-ONLY account HTTP request on `acct_id`'s dedicated READ executor:
    - Physically separate from mutations/orders/cancels (`_account_http_write_executors[acct_id]`)!
    - Coalesces identical concurrent reads ONLY within the same per-account mutation version (`:v{ver}`)
      so a post-mutation refresh NEVER merges onto a stale pre-mutation read!
    - Queues up to `_HTTP_READ_MAX_QUEUED_PER_ACCOUNT` (16) distinct reads briefly before returning 503!
    """
    eff_timeout = _HTTP_READ_TIMEOUT_SEC if timeout_sec is None else float(timeout_sec)
    loop = asyncio.get_running_loop()

    with _http_inflight_lock:
        ver = _account_mutation_versions.get(acct_id, 0)
        ckey: Optional[tuple[str, str]] = (
            (acct_id, f"{coalesce_key}:v{ver}") if coalesce_key else None
        )
        shared_fut: Optional[asyncio.Future[Any]] = None
        if ckey is not None:
            existing = _read_coalesce_futs.get(ckey)
            if existing is not None and not existing.done() and existing.get_loop() is loop:
                shared_fut = existing

        if shared_fut is None:
            cur = _http_read_inflight_counts.get(acct_id, 0)
            if cur >= _HTTP_READ_MAX_QUEUED_PER_ACCOUNT:
                raise HTTPException(
                    status_code=503,
                    detail=f"帳號 {acct_id} 讀取佇列忙碌（不影響下單與其他帳號），請稍後重試",
                )
            _http_read_inflight_counts[acct_id] = cur + 1

            def _runner() -> Any:
                try:
                    return fn(*args)
                finally:
                    with _http_inflight_lock:
                        _http_read_inflight_counts[acct_id] = max(
                            _http_read_inflight_counts.get(acct_id, 1) - 1, 0
                        )

            fut = loop.run_in_executor(_get_account_http_read_executor(acct_id), _runner)
            if ckey is not None:
                _read_coalesce_futs[ckey] = fut

                def _cleanup_coalesce(_f: asyncio.Future[Any], _k: tuple[str, str] = ckey) -> None:
                    with _http_inflight_lock:
                        if _read_coalesce_futs.get(_k) is _f:
                            _read_coalesce_futs.pop(_k, None)

                fut.add_done_callback(_cleanup_coalesce)
            shared_fut = fut

    try:
        return await asyncio.wait_for(asyncio.shield(shared_fut), timeout=eff_timeout)
    except asyncio.TimeoutError as exc:
        raise HTTPException(
            status_code=503,
            detail=f"帳號 {acct_id} 讀取逾時（{eff_timeout:.0f}s，不影響下單與其他帳號），請稍後重新整理",
        ) from exc


class _WriteQueueFull(HTTPException):
    """Admission failed before the account worker was started."""


async def _run_account_http_mutation(
    acct_id: str,
    fn: Any,
    *args: Any,
    timeout_sec: Optional[float] = None,
    idempotency_key: Optional[str] = None,
    on_late_result: Optional[Any] = None,
    unknown_outcome_on_timeout: bool = True,
) -> Any:
    """P0-1 / P1-2 (Round 4): Run a MUTATING account HTTP operation (order/cancel/bot/settings) on `acct_id`'s
    dedicated WRITE executor (NEVER blocked by page refreshes or other accounts!), with:
    1) In-flight idempotency key guard -> immediate HTTP 409 if the same key is still executing!
    2) Per-thread `cancel_evt` + `deadline_mono` -> queued mutations abort cleanly BEFORE touching broker/DB
       if the HTTP caller already timed out (ZERO late duplicate orders)!
    3) Race-free late-result handoff (`handoff_lock`) -> if a broker call was already in flight when HTTP timed
       out and finishes later, `on_late_result(res)` delivers Telegram alerts & WS refresh!
    4) Safe HTTP 504 messaging -> NEVER tells the user to blindly retry when order outcome may be unknown!
    """
    eff_timeout = _HTTP_STEP_TIMEOUT_SEC if timeout_sec is None else float(timeout_sec)
    idem_slot = (acct_id, idempotency_key) if idempotency_key else None
    with _http_inflight_lock:
        if idem_slot is not None and idem_slot in _inflight_idem_keys:
            raise HTTPException(
                status_code=409,
                headers={"X-Idempotency-State": "processing"},
                detail="相同請求（X-Idempotency-Key）仍在處理中，請先檢查歷史委託紀錄，切勿重複送單",
            )
        cur = _http_write_inflight_counts.get(acct_id, 0)
        if cur >= _HTTP_MAX_INFLIGHT_PER_ACCOUNT:
            raise _WriteQueueFull(
                status_code=503,
                detail=f"帳號 {acct_id} 寫入佇列忙碌或券商連線異常（不影響其他帳號），請先檢查委託狀態後再操作",
            )
        _http_write_inflight_counts[acct_id] = cur + 1
        if idem_slot is not None:
            _inflight_idem_keys.add(idem_slot)

    cancel_evt = threading.Event()
    broker_entered_evt = threading.Event()
    deadline_mono = time.monotonic() + eff_timeout
    handoff_lock = threading.Lock()
    handoff_state: dict[str, Any] = {
        "caller_timed_out": False,
        "worker_finished": False,
        "result": None,
        "delivered": False,
    }

    def _runner() -> Any:
        try:
            res = run_with_mutation_context(cancel_evt, deadline_mono, broker_entered_evt, fn, *args)
            deliver_late = False
            with handoff_lock:
                handoff_state["result"] = res
                handoff_state["worker_finished"] = True
                if handoff_state["caller_timed_out"] and not handoff_state["delivered"]:
                    handoff_state["delivered"] = True
                    deliver_late = True
            if deliver_late and on_late_result is not None:
                try:
                    on_late_result(res)
                except Exception:
                    logger.exception("Late mutation result handoff failed for %s", acct_id)
            return res
        finally:
            _bump_account_mutation_version(acct_id)
            with _http_inflight_lock:
                _http_write_inflight_counts[acct_id] = max(
                    _http_write_inflight_counts.get(acct_id, 1) - 1, 0
                )
                if idem_slot is not None:
                    _inflight_idem_keys.discard(idem_slot)

    loop = asyncio.get_running_loop()
    fut = loop.run_in_executor(_get_account_http_write_executor(acct_id), _runner)
    try:
        return await asyncio.wait_for(asyncio.shield(fut), timeout=eff_timeout)
    except MutationCancelledError as exc:
        raise HTTPException(
            status_code=504,
            detail=str(exc),
        ) from exc
    except asyncio.TimeoutError as exc:
        cancel_evt.set()
        deliver_here = False
        late_res = None
        with handoff_lock:
            handoff_state["caller_timed_out"] = True
            if handoff_state["worker_finished"] and not handoff_state["delivered"]:
                handoff_state["delivered"] = True
                deliver_here = True
                late_res = handoff_state["result"]
        if deliver_here and on_late_result is not None:
            try:
                on_late_result(late_res)
            except Exception:
                logger.exception("Late mutation timeout handoff failed for %s", acct_id)
        if unknown_outcome_on_timeout:
            detail_msg = (
                f"帳號 {acct_id} 送單／操作逾時（{eff_timeout:.0f}s）：結果不明，切勿盲目重複送單！"
                + ("請先檢查歷史委託紀錄與永豐大戶投 App 確認狀態" if acct_id in LIVE_ACCOUNT_IDS else "請先檢查歷史委託紀錄確認狀態")
            )
        else:
            detail_msg = f"帳號 {acct_id} 操作逾時（{eff_timeout:.0f}s），請先重新整理確認目前狀態"
        raise HTTPException(status_code=504, detail=detail_msg) from exc


# Backwards-compatible alias for mutation callers
_run_account_http = _run_account_http_mutation


async def _run_in_account_step(
    acct_id: str,
    step_key: str,
    timeout_sec: float,
    fn: Any,
    *args: Any,
    on_late_events: Optional[Any] = None,
    lock_group: Optional[str] = None,
) -> Any:
    """P0-1 / P2-1 / P2-3: Run a blocking monitor step on `acct_id`'s OWN dedicated monitor executor with:
    1) Non-stacking in-flight guard (`threading.Event`) — NEVER spawns a second thread while prior call is hung!
    2) Race-free late-result handoff — stores `result` & `delivered` inside `handoff_state` under `handoff_lock`
       so BOTH worker-first AND timeout-first orderings deliver late fill events EXACTLY ONCE (ZERO lost fills!).
    """
    inflight_key = (acct_id, lock_group or step_key)
    done_evt = threading.Event()
    started_mono = time.monotonic()
    with _monitor_inflight_lock:
        prev_evt = _monitor_inflight_events.get(inflight_key)
        if prev_evt is not None and not prev_evt.is_set():
            prev_meta = _monitor_inflight_started.get(inflight_key)
            age_s = int(started_mono - prev_meta[0]) if prev_meta else 0
            prev_step = prev_meta[1] if prev_meta else step_key
            raise TimeoutError(
                f"step {step_key} still running from previous tick ({prev_step} stuck {age_s}s, skipped duplicate thread)"
            )
        _monitor_inflight_events[inflight_key] = done_evt
        _monitor_inflight_started[inflight_key] = (started_mono, step_key)

    handoff_lock = threading.Lock()
    handoff_state: dict[str, Any] = {
        "caller_timed_out": False,
        "worker_finished": False,
        "result": None,
        "delivered": False,
    }

    def _runner() -> Any:
        try:
            res = fn(*args)
            deliver_late = False
            with handoff_lock:
                handoff_state["result"] = res
                handoff_state["worker_finished"] = True
                if handoff_state["caller_timed_out"] and not handoff_state["delivered"]:
                    handoff_state["delivered"] = True
                    deliver_late = True
            if deliver_late and on_late_events is not None and isinstance(res, list) and res:
                try:
                    on_late_events(res)
                except Exception:
                    logger.exception("Late-event callback failed for %s:%s", acct_id, step_key)
            return res
        finally:
            done_evt.set()
            with _monitor_inflight_lock:
                if _monitor_inflight_events.get(inflight_key) is done_evt:
                    _monitor_inflight_events.pop(inflight_key, None)
                    _monitor_inflight_started.pop(inflight_key, None)

    def _handoff_on_abort() -> None:
        deliver_here = False
        late_res = None
        with handoff_lock:
            handoff_state["caller_timed_out"] = True
            if handoff_state["worker_finished"] and not handoff_state["delivered"]:
                handoff_state["delivered"] = True
                deliver_here = True
                late_res = handoff_state["result"]
        if deliver_here and on_late_events is not None and isinstance(late_res, list) and late_res:
            try:
                on_late_events(late_res)
            except Exception:
                logger.exception("Late-event abort handoff failed for %s:%s", acct_id, step_key)

    loop = asyncio.get_running_loop()
    fut = loop.run_in_executor(_get_account_executor(acct_id), _runner)
    try:
        res = await asyncio.wait_for(asyncio.shield(fut), timeout=timeout_sec)
        _touch_monitor_heartbeat(acct_id)
        return res
    except asyncio.TimeoutError as exc:
        _handoff_on_abort()
        _touch_monitor_heartbeat(acct_id)
        raise TimeoutError(f"{step_key} timeout after {timeout_sec}s") from exc
    except asyncio.CancelledError:
        # R1-P2-3: Hand off late fill results even if task is cancelled mid-step!
        _handoff_on_abort()
        raise


async def _run_account_monitor_tick(acct_id: BrokerType) -> None:
    """P0-1 / P0-2 / P1-1 / P1-3 / P1-6 / P2-1:
    Execute ONE completely fault-isolated & resource-isolated monitoring tick on `acct_id`'s own executor.
    - Never clears errors if ANY step failed or timed out.
    - Runs per-account startup recovery (Step -1) with automatic retry before trading evaluation.
    - Delivers late-completing fill events via `on_late_events` even if a step exceeded `_MONITOR_STEP_TIMEOUT_SEC`.
    """
    settings: Optional[AppSettings] = None
    acct_engine_for_cancel: Optional[StrategyEngine] = None
    rec_events: list[dict[str, Any]] = []
    comp_events: list[dict[str, Any]] = []
    eval_events: list[dict[str, Any]] = []
    events_flushed = False
    recon_changed = False
    acct_label = DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id)
    tick_errors: list[str] = []

    def _deliver_late(acct_engine_ref: StrategyEngine, late_evs: list[dict[str, Any]]) -> None:
        if not late_evs:
            return
        acct_engine_ref._tag_events(late_evs)
        enqueue_telegram_events(late_evs, account_id=acct_id, account_label=acct_label)
        ws_manager.broadcast_threadsafe(
            {"type": "refresh", "account_id": acct_id, "events": late_evs}
        )

    async def _get_alert_settings() -> Optional[AppSettings]:
        if settings is not None:
            return settings
        try:
            return await _read_global_settings_offloop(timeout_sec=3.0)
        except Exception:
            return _get_cached_global_settings_fast()

    async def _finalize_tick(is_monitored_tick: bool) -> None:
        """P1-3 / P1-4: Record clean vs errored tick status and emit out-of-engine Telegram alerts
        after `_MONITOR_ALERT_FAIL_THRESHOLD` consecutive failures or `_MONITOR_STALE_SEC` without success,
        repeating every `_MONITOR_ALERT_REPEAT_SEC` and sending a recovery alert when healthy again!
        """
        nonlocal acct_label
        now_ts = time.time()
        if not tick_errors:
            _monitor_last_errors[acct_id] = ""
            _monitor_last_success_ts[acct_id] = now_ts
            _monitor_status_code[acct_id] = "ok" if is_monitored_tick else "idle"
            _monitor_consecutive_failures[acct_id] = 0
            if _monitor_alert_active.get(acct_id):
                _monitor_alert_active[acct_id] = False
                tg_s = await _get_alert_settings()
                if tg_s is not None:
                    enqueue_telegram_html(
                        tg_s,
                        f"{_account_badge_prefix(acct_id, acct_label)}<b>[✅ 背景監控已恢復正常]</b> "
                        + ("盯盤與移動停利已恢復運作。" if acct_id in PAPER_ACCOUNT_IDS else "盯盤、移動停利與券商對帳已恢復運作。"),
                    )
            return

        joined = " | ".join(tick_errors)
        _monitor_last_errors[acct_id] = joined
        status_code = (
            "timeout"
            if any("timeout" in e.lower() or "still running" in e.lower() for e in tick_errors)
            else "error"
        )
        _monitor_status_code[acct_id] = status_code
        if not is_monitored_tick:
            return

        fails = _monitor_consecutive_failures.get(acct_id, 0) + 1
        _monitor_consecutive_failures[acct_id] = fails
        ref_ts = _monitor_last_success_ts.get(acct_id) or _monitor_started_ts.get(acct_id)
        is_stale = ref_ts is not None and (now_ts - ref_ts) >= _MONITOR_STALE_SEC
        if fails >= _MONITOR_ALERT_FAIL_THRESHOLD or is_stale:
            now_mono = time.monotonic()
            was_active = _monitor_alert_active.get(acct_id, False)
            last_alert = _monitor_last_alert_mono.get(acct_id, 0.0)
            if (not was_active) or ((now_mono - last_alert) >= _MONITOR_ALERT_REPEAT_SEC):
                _monitor_alert_active[acct_id] = True
                _monitor_last_alert_mono[acct_id] = now_mono
                tg_s = await _get_alert_settings()
                if tg_s is not None:
                    enqueue_telegram_html(
                        tg_s,
                        (
                            f"{_account_badge_prefix(acct_id, acct_label)}<b>[🚨 背景監控異常警示]</b> "
                            f"連續異常 {fails} 次（狀態：{esc(status_code)}）\n"
                            f"原因：{esc(joined[:240])}\n"
                            + (
                                "移動停利／自動補單暫時受阻，請立即檢查伺服器與行情來源！"
                                if acct_id in PAPER_ACCOUNT_IDS
                                else "移動停利／自動補單／對帳暫時受阻，請立即檢查伺服器與券商連線！"
                            )
                        ),
                    )

    should_monitor = False
    try:
        if _is_monkeypatched_single_engine():
            if acct_id != db.active_mode:
                _monitor_status_code[acct_id] = "idle"
                return
            acct_db, acct_engine = db, engine
            acct_engine_for_cancel = acct_engine
            should_monitor = True
            should_try_connect = acct_engine.broker.broker_type not in PAPER_ACCOUNT_IDS
        else:
            acct = account_manager.get_account(acct_id)
            acct_db, acct_engine = acct.db, acct.engine
            acct_engine_for_cancel = acct_engine
            acct_label = _get_cached_account_label(acct_id)

            # Step -2 (P2-2): ALWAYS retry persisting an unsaved in-memory emergency kill latch until saved!
            if acct_engine._emergency_kill_latch:
                try:
                    p_ok, newly_saved, p_err = await _run_in_account_step(
                        acct_id,
                        "persist_kill_latch",
                        min(10.0, _MONITOR_STEP_TIMEOUT_SEC),
                        acct_engine.ensure_kill_latch_persisted,
                    )
                    if not p_ok:
                        tick_errors.append(f"persist_kill_latch: {p_err}")
                    elif newly_saved:
                        tg_s = await _get_alert_settings()
                        if tg_s is not None:
                            enqueue_telegram_html(
                                tg_s,
                                f"{_account_badge_prefix(acct_id, acct_label)}<b>[✅ 急停旗標已補寫入資料庫]</b> 此帳號即使重啟仍會維持急停鎖定。",
                            )
                except Exception as exc:
                    logger.exception("Step -2 [%s] (persist_kill_latch) failed", acct_id)
                    tick_errors.append(f"persist_kill_latch: {exc}")

            try:
                should_monitor = await _run_in_account_step(
                    acct_id,
                    "monitor_check",
                    min(15.0, _MONITOR_STEP_TIMEOUT_SEC),
                    account_manager.is_account_monitored,
                    acct_id,
                )
            except Exception as exc:
                logger.exception(
                    "Monitor target check failed for %s — failing CLOSED (keeping monitored)", acct_id
                )
                tick_errors.append(f"monitor_check: {exc}")
                should_monitor = acct_id not in PAPER_ACCOUNT_IDS
            _monitor_is_monitored_cache[acct_id] = bool(should_monitor)

            if not should_monitor:
                await _finalize_tick(is_monitored_tick=False)
                return

            # Step -1 (P1-1): Per-account non-blocking startup recovery with automatic retry!
            if acct_id not in account_manager._recovered_accounts:
                try:
                    rec_events = await _run_in_account_step(
                        acct_id,
                        "startup_recover",
                        _MONITOR_STEP_TIMEOUT_SEC,
                        account_manager.ensure_account_startup_recovered,
                        acct_id,
                        on_late_events=lambda evs, eng=acct_engine: _deliver_late(eng, evs),
                        lock_group="engine",
                    )
                except Exception as exc:
                    logger.exception("Background step -1 [%s] (startup_recover) failed", acct_id)
                    tick_errors.append(f"startup_recover: {exc}")
                # Do NOT run trading evaluation until startup crash-recovery succeeds cleanly (next tick retries!)
                if acct_id not in account_manager._recovered_accounts:
                    if not tick_errors:
                        tick_errors.append("startup_recover: incomplete")
                    await _finalize_tick(is_monitored_tick=True)
                    return

            try:
                has_creds = await _run_in_account_step(
                    acct_id,
                    "cred_check",
                    min(10.0, _MONITOR_STEP_TIMEOUT_SEC),
                    account_manager._has_broker_credentials,
                    acct,
                )
                is_conn = acct_engine.broker.get_status().connected
                should_try_connect = acct_id not in PAPER_ACCOUNT_IDS and (has_creds or is_conn)
            except Exception as exc:
                logger.exception("Credential/status check failed for %s", acct_id)
                tick_errors.append(f"cred_check: {exc}")
                should_try_connect = acct_id not in PAPER_ACCOUNT_IDS

        # 0) Load settings & ensure broker connection health
        try:
            ver_s0 = _get_global_settings_cache_version()
            settings = await _run_in_account_step(
                acct_id,
                "get_settings",
                min(15.0, _MONITOR_STEP_TIMEOUT_SEC),
                acct_db.get_settings,
            )
            _cache_global_settings(settings, expected_version=ver_s0)
            acct_label = _cache_account_label(
                acct_id, acct_engine.get_account_display_label(settings)
            )
            if acct_engine.broker.broker_type not in PAPER_ACCOUNT_IDS and should_try_connect:
                was_unhealthy = not acct_engine.broker.is_healthy()
                if not was_unhealthy:
                    still_ok = await _run_in_account_step(
                        acct_id,
                        "session_probe",
                        min(20.0, _MONITOR_STEP_TIMEOUT_SEC),
                        acct_engine.broker.check_session_health,
                        lock_group="engine",
                    )
                    if not still_ok:
                        was_unhealthy = True
                if was_unhealthy or not acct_engine.broker.is_healthy():
                    reconnected = await _run_in_account_step(
                        acct_id,
                        "ensure_connected",
                        _MONITOR_STEP_TIMEOUT_SEC,
                        acct_engine.ensure_broker_connected_safe,
                        lock_group="engine",
                    )
                    if reconnected:
                        # Immediately re-verify positions & USD cash right after broker self-recovery!
                        _last_reconcile_mono[acct_id] = 0.0
        except Exception as exc:
            logger.exception(
                "Background step 0 [%s] (settings / broker ensure_connected) failed", acct_id
            )
            tick_errors.append(f"step0: {exc}")

        # 1) Pre-open 15-minute Telegram digest (22:15 TW winter / 21:15 summer)
        try:
            if settings is not None:
                # P2-1: Pass already-loaded `settings` so get_market_session does ZERO SQLite I/O on event loop!
                session = acct_engine.get_market_session(settings=settings)
                if session.is_preopen_digest_window:
                    today_key = session.next_rth_exec_iso[:10]
                    if _last_preopen_digest_day.get(acct_id) != today_key:
                        queued_list = await _run_in_account_step(
                            acct_id,
                            "digest_comp",
                            min(15.0, _MONITOR_STEP_TIMEOUT_SEC),
                            acct_db.list_compensation_orders,
                            "queued",
                        )
                        if queued_list:
                            _last_preopen_digest_day[acct_id] = today_key
                            lines = [
                                (
                                    f"{_account_badge_prefix(acct_id, acct_label)}<b>[台股開盤前 15 分鐘彙整]</b> 以下排隊意圖將於 09:00 開盤後依條件自動送出"
                                    if account_market(acct_id) == "TW"
                                    else f"{_account_badge_prefix(acct_id, acct_label)}<b>[開盤前 15 分鐘彙整]</b> 預計 {esc(session.next_rth_exec_tw)} 自動補償掛單"
                                ),
                                f"{'排隊中委託意圖' if account_market(acct_id) == 'TW' else '待補償排隊單'}：{len(queued_list)} 筆",
                            ]
                            cur_dig = "NT$" if account_currency(acct_id) == "TWD" else "$"
                            for q in queued_list[:6]:
                                guard_txt = (
                                    f"防追高 +{q.max_chase_pct:g}%"
                                    if q.action == "BUY"
                                    else f"防賤賣 -{q.max_drop_pct:g}%"
                                )
                                lines.append(
                                    f"• {esc(q.symbol)} {esc(q.action)} {q.quantity}股 (原觸發 {cur_dig}{q.original_trigger_price:.2f}, {esc(guard_txt)})"
                                )
                            enqueue_telegram_html(settings, "\n".join(lines))
        except Exception as exc:
            logger.exception("Background step 1 [%s] (pre-open digest) failed", acct_id)
            tick_errors.append(f"step1: {exc}")

        # 2) Flush queued compensation orders once past RTH open buffer
        try:
            comp_events = await _run_in_account_step(
                acct_id,
                "comp_queue",
                _MONITOR_STEP_TIMEOUT_SEC,
                acct_engine.process_compensation_queue,
                False,
                on_late_events=lambda evs, eng=acct_engine: _deliver_late(eng, evs),
                lock_group="engine",
            )
        except Exception as exc:
            logger.exception("Background step 2 [%s] (process_compensation_queue) failed", acct_id)
            tick_errors.append(f"step2: {exc}")

        # 3) Sync open broker orders + evaluate active bots
        try:
            eval_events = await _run_in_account_step(
                acct_id,
                "eval_bots",
                _MONITOR_STEP_TIMEOUT_SEC,
                acct_engine.evaluate_all_bots,
                on_late_events=lambda evs, eng=acct_engine: _deliver_late(eng, evs),
                lock_group="engine",
            )
            # R1-P2-2: Surface isolated stage/sync errors into tick_errors so /api/health & alerts NEVER stay silently green!
            stage_errs = acct_engine.get_last_eval_stage_errors()
            for se in stage_errs:
                tick_errors.append(f"step3_stage:{se}")
        except Exception as exc:
            logger.exception("Background step 3 [%s] (evaluate_all_bots) failed", acct_id)
            tick_errors.append(f"step3: {exc}")
            # Only attempt sync_broker_orders fallback if step 3 wasn't a lock/hang timeout!
            if not isinstance(exc, TimeoutError):
                try:
                    eval_events = await _run_in_account_step(
                        acct_id,
                        "sync_orders",
                        _MONITOR_STEP_TIMEOUT_SEC,
                        acct_engine.sync_broker_orders,
                        on_late_events=lambda evs, eng=acct_engine: _deliver_late(eng, evs),
                        lock_group="engine",
                    )
                except Exception as exc2:
                    logger.exception("Background step 3 fallback [%s] (sync_broker_orders) failed", acct_id)
                    tick_errors.append(f"step3_fallback: {exc2}")

        combined = rec_events + comp_events + eval_events
        acct_engine._tag_events(combined, settings)

        # 3b) R2 P2-2: Non-blocking lock-free background refresh of ALL held non-paper quotes & FX
        _schedule_held_valuation_refresh(acct_id, acct_engine)

        # 4) Periodic Broker Holdings + Account USD Cash Reconciliation (isolated per account)
        try:
            if (
                settings is not None
                and acct_engine.broker.broker_type not in PAPER_ACCOUNT_IDS
                and acct_engine.broker.is_healthy()
            ):
                recon_interval_sec = max(int(settings.reconcile_interval_minutes or 5), 1) * 60
                # Quota saver: in a price-frozen window (weekend / holiday / after the final close) with NO
                # tracked live broker orders, positions & cash cannot change -> reconcile every 30 min instead
                # of every few minutes. Fills / manual "立即同步" / reconnects still trigger an immediate check.
                quiet_idle_fn = getattr(acct_engine.broker, "_is_quiet_idle", None)
                try:
                    if callable(quiet_idle_fn) and quiet_idle_fn():
                        recon_interval_sec = max(recon_interval_sec, _QUIET_RECONCILE_INTERVAL_SEC)
                except Exception:
                    pass
                # Active self-verification: while a mismatch is open, re-check every 60s until resolved!
                if _last_mismatch_sig.get(acct_id, ""):
                    recon_interval_sec = min(recon_interval_sec, 60)
                now_mono = time.monotonic()
                prev_recon = _last_reconcile_mono.get(acct_id, 0.0)
                if now_mono - prev_recon >= recon_interval_sec or any(
                    ev.get("event") in ("order_filled", "order_partial_filled", "late_fill_recovered")
                    for ev in combined
                ):
                    _last_reconcile_mono[acct_id] = now_mono
                    recon = await _run_in_account_step(
                        acct_id,
                        "reconcile",
                        _MONITOR_STEP_TIMEOUT_SEC,
                        acct_engine.reconcile_positions,
                        lock_group="engine",
                    )
                    recon_changed = True
                    recon_status = str(recon.get("status") or "")
                    if recon_status == "mismatch":
                        sig_key = _compute_reconcile_mismatch_sig(acct_id, recon)
                        if sig_key != _last_mismatch_sig.get(acct_id, ""):
                            _last_mismatch_sig[acct_id] = sig_key
                            enqueue_telegram_html(
                                settings,
                                _format_reconcile_mismatch_telegram_html(acct_id, acct_label, recon),
                            )
                    elif recon_status in ("matched", "ok"):
                        # R1-P3-3 / Phase 5 P2-4 / R3 P2-4: Only clear mismatch & send recovery alert when
                        # cash reconciliation is NOT `unverified`!
                        cash_r = recon.get("cash") or {}
                        if cash_r.get("status") != "unverified":
                            had_mismatch = bool(_last_mismatch_sig.get(acct_id, ""))
                            _last_mismatch_sig[acct_id] = ""
                            _last_mismatch_cash_sig[acct_id] = ""
                            if had_mismatch:
                                ccy_zh = "台幣" if account_currency(acct_id) == "TWD" else "美元"
                                enqueue_telegram_html(
                                    settings,
                                    f"{_account_badge_prefix(acct_id, acct_label)}<b>[✅ 券商 API 對帳已恢復一致]</b> "
                                    + (
                                        f"庫存與{ccy_zh}交割戶餘額均已重新核對無誤。"
                                        if cash_r.get("supported")
                                        else "庫存已重新核對無誤（模擬帳號資金以本機模擬資金池為準，不與券商餘額對帳）。"
                                    ),
                                )
                        if cash_r.get("auto_synced") and not cash_r.get("fee_rebate_adjusted"):
                            enqueue_telegram_html(
                                settings,
                                f"{_account_badge_prefix(acct_id, acct_label)}<b>[券商資金自動對齊]</b> {esc(cash_r.get('message', ''))}",
                            )
        except Exception as exc:
            logger.exception("Background step 4 [%s] (reconcile_positions) failed", acct_id)
            tick_errors.append(f"step4: {exc}")

        # 5) Queue Telegram notifications (non-blocking!) + broadcast WebSocket refresh
        try:
            if combined:
                tg_s = await _get_alert_settings()
                enqueue_telegram_events(
                    combined, account_id=acct_id, account_label=acct_label, settings=tg_s
                )
                events_flushed = True
                await ws_manager.broadcast(
                    {"type": "refresh", "account_id": acct_id, "events": combined}
                )
            elif recon_changed:
                await ws_manager.broadcast({"type": "refresh", "account_id": acct_id})
        except Exception as exc:
            logger.exception("Background step 5 [%s] (notifications / WS broadcast) failed", acct_id)
            tick_errors.append(f"step5: {exc}")

        # P1-3 / P1-4: Finalize status + emit out-of-engine Telegram alert/recovery!
        await _finalize_tick(is_monitored_tick=should_monitor)
    except asyncio.CancelledError:
        # R1-P2-3: Flush any already-collected fill/recovery events BEFORE exiting on cancellation!
        if not events_flushed and acct_engine_for_cancel is not None:
            pending_evs = rec_events + comp_events + eval_events
            if pending_evs:
                try:
                    _deliver_late(acct_engine_for_cancel, pending_evs)
                except Exception:
                    logger.exception("Failed flushing collected events on cancellation for %s", acct_id)
        raise
    except Exception as exc:
        logger.exception("Unhandled error in monitor tick for account %s", acct_id)
        tick_errors.append(f"tick: {exc}")
        await _finalize_tick(is_monitored_tick=True)
    finally:
        _touch_monitor_heartbeat(acct_id)


async def _account_monitor_loop(acct_id: BrokerType, gen: int) -> None:
    """P0-2 / P1-6 / R1-P3-2: Dedicated per-account background monitoring loop with generation exit guard."""
    while not _monitor_shutdown:
        if _monitor_generations.get(acct_id) != gen:
            logger.info("Superseded monitor loop for %s (gen=%d) exiting cleanly", acct_id, gen)
            return
        try:
            await _run_account_monitor_tick(acct_id)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            logger.exception("Monitor loop top-level catch for %s", acct_id)
            _monitor_last_errors[acct_id] = f"loop: {exc}"
            _monitor_status_code[acct_id] = "error"
            _touch_monitor_heartbeat(acct_id)
        if _monitor_generations.get(acct_id) != gen or _monitor_shutdown:
            return
        await asyncio.sleep(10)


def _spawn_supervised_monitor(acct_id: BrokerType, force_replace: bool = False) -> asyncio.Task[Any]:
    """P0-2 / R1-P3-1 / R1-P3-2: Spawn a per-account monitor task with duplicate-spawn & generation protection."""
    existing = _monitor_tasks.get(acct_id)
    if existing is not None and not existing.done() and not force_replace:
        return existing
    gen = _monitor_generations.get(acct_id, 0) + 1
    _monitor_generations[acct_id] = gen
    _monitor_started_ts[acct_id] = time.time()
    _touch_monitor_heartbeat(acct_id)
    task = asyncio.create_task(_account_monitor_loop(acct_id, gen), name=f"monitor-{acct_id}-g{gen}")
    _monitor_tasks[acct_id] = task

    def _on_done(t: asyncio.Task[Any], _g: int = gen) -> None:
        if _monitor_shutdown or t.cancelled() or _monitor_generations.get(acct_id) != _g:
            return
        exc = t.exception()
        logger.critical(
            "Supervised monitor task for %s exited unexpectedly (%r) — auto-restarting!",
            acct_id,
            exc,
        )
        _monitor_last_errors[acct_id] = f"restarted_after_crash: {exc}"
        _monitor_status_code[acct_id] = "error"
        try:
            tg_s = _get_cached_global_settings_fast()
            if tg_s is not None:
                enqueue_telegram_html(
                    tg_s,
                    f"{_account_badge_prefix(acct_id)}<b>[⚠️ 監控任務異常重啟]</b> 背景監控已自動拉起（原因：{esc(exc)}）",
                )
        except Exception:
            pass
        loop = ws_manager.loop
        if loop and loop.is_running() and not _monitor_shutdown:
            loop.call_later(2.0, _spawn_supervised_monitor, acct_id)

    task.add_done_callback(_on_done)
    return task


def _spawn_supervised_telegram_worker(force_replace: bool = False) -> asyncio.Task[Any]:
    """Supervise _telegram_worker with duplicate-spawn & generation protection."""
    global _telegram_task, _telegram_generation
    if _telegram_task is not None and not _telegram_task.done() and not force_replace:
        return _telegram_task
    _telegram_generation += 1
    gen = _telegram_generation
    task = asyncio.create_task(_telegram_worker(expected_gen=gen), name=f"telegram-worker-g{gen}")
    _telegram_task = task

    def _on_done(t: asyncio.Task[Any], _g: int = gen) -> None:
        if _monitor_shutdown or t.cancelled() or _telegram_generation != _g:
            return
        exc = t.exception()
        logger.critical("Telegram worker exited unexpectedly (%r) — auto-restarting!", exc)
        loop = ws_manager.loop
        if loop and loop.is_running() and not _monitor_shutdown:
            loop.call_later(2.0, _spawn_supervised_telegram_worker)

    task.add_done_callback(_on_done)
    return task


def _collect_hung_inflight_steps(now_mono: Optional[float] = None) -> list[dict[str, Any]]:
    """R1-P1-5: Inspect active in-flight executor steps and report any step exceeding `_MONITOR_STEP_HUNG_ALERT_SEC`."""
    now_m = time.monotonic() if now_mono is None else float(now_mono)
    hung: list[dict[str, Any]] = []
    with _monitor_inflight_lock:
        for (aid, group), evt in list(_monitor_inflight_events.items()):
            if evt.is_set():
                continue
            meta = _monitor_inflight_started.get((aid, group))
            if not meta:
                continue
            started_m, step_name = meta
            age_s = max(now_m - started_m, 0.0)
            if age_s >= _MONITOR_STEP_HUNG_ALERT_SEC:
                hung.append(
                    {
                        "account_id": aid,
                        "lock_group": group,
                        "step": step_name,
                        "age_sec": round(age_s, 1),
                    }
                )
    return hung


def _supervised_exit_enabled() -> bool:
    return (os.environ.get("GRIDTRADER_SUPERVISED_EXIT") or "").strip().lower() in (
        "1",
        "true",
        "yes",
    )


async def _persist_all_engaged_kill_latches_before_exit(timeout_sec: float = 3.0) -> bool:
    """R2-P2-2: Before any supervised process exit (`os._exit(75)`), ensure EVERY engaged in-memory
    `_emergency_kill_latch` is safely persisted to SQLite OR a fsynced fallback marker file!
    Returns True ONLY when it is 100% safe to exit without losing any engaged emergency kill!
    """
    engines_to_check: list[tuple[str, StrategyEngine]] = []
    if _is_monkeypatched_single_engine():
        engines_to_check.append((str(db.active_mode), engine))
    else:
        for acct in account_manager.iter_accounts():
            engines_to_check.append((acct.account_id, acct.engine))

    loop = asyncio.get_running_loop()
    for acct_id_k, eng_k in engines_to_check:
        if not eng_k._emergency_kill_latch:
            continue
        persisted_ok = False
        try:
            fut = loop.run_in_executor(_get_kill_executor(), eng_k.ensure_kill_latch_persisted)
            ok_db, _newly, _err = await asyncio.wait_for(asyncio.shield(fut), timeout=timeout_sec)
            persisted_ok = bool(ok_db)
        except Exception:
            logger.exception("Pre-exit kill latch DB persistence failed for %s", acct_id_k)
        if not persisted_ok:
            marker_ok = eng_k.write_kill_latch_marker()
            if not marker_ok:
                logger.critical(
                    "REFUSING supervised process exit: engaged emergency kill latch on %s could not be persisted to DB OR marker file!",
                    acct_id_k,
                )
                return False
    return True


async def _run_monitor_watchdog_once() -> list[str]:
    """Supervisor watchdog pass (R1-P1-5 / P2-3 / P3-1 / P3-2):
    - Respawns dead Telegram worker and dead monitors (never creating duplicates).
    - Uses monotonic heartbeats + host-sleep grace window so PC sleep never false-kills healthy monitors.
    - Detects permanently wedged executor steps (`_monitor_inflight_started` age), marks health degraded,
      sends critical alert, and triggers clean supervised restart under systemd (`GRIDTRADER_SUPERVISED_EXIT=1`)
      if a monitored account's broker call stays wedged >= `_MONITOR_WEDGED_EXIT_SEC`!
    """
    actions: list[str] = []
    if _monitor_shutdown:
        return actions
    now_mono = time.monotonic()
    in_sleep_grace = now_mono < _watchdog_resume_grace_until_mono

    if _telegram_task is None or _telegram_task.done():
        logger.warning("Watchdog detected inactive Telegram worker — respawning")
        _spawn_supervised_telegram_worker()
        actions.append("respawned:telegram-worker")

    # 1) R1-P1-5: Detect stuck in-flight broker/DB threads directly (even when tick loop keeps updating heartbeat!)
    hung_steps = _collect_hung_inflight_steps(now_mono)
    for hs in hung_steps:
        aid = str(hs["account_id"])
        age_s = float(hs["age_sec"])
        step_name = str(hs["step"])
        _monitor_status_code[aid] = "hung"
        _monitor_last_errors[aid] = f"hung_step:{step_name}({int(age_s)}s)"
        actions.append(f"hung_step:{aid}:{step_name}")
        last_alert = _monitor_hung_alert_mono.get(aid, 0.0)
        if (now_mono - last_alert) >= 600.0:
            _monitor_hung_alert_mono[aid] = now_mono
            logger.critical(
                "Watchdog detected HUNG in-flight step %s on account %s for %.0fs!",
                step_name,
                aid,
                age_s,
            )
            try:
                tg_s = _get_cached_global_settings_fast()
                if tg_s is not None:
                    enqueue_telegram_html(
                        tg_s,
                        (
                            f"{_account_badge_prefix(aid)}<b>[🚨 偵測到背景步驟永久卡滯]</b> "
                            f"步驟 <code>{esc(step_name)}</code> 已卡住 {int(age_s)} 秒。"
                            + (
                                f"若達 {int(_MONITOR_WEDGED_EXIT_SEC)} 秒將由 systemd 自動安全重啟恢復並對帳。"
                                if _supervised_exit_enabled()
                                else ("請檢查資料庫／行情來源或重啟服務。" if aid in PAPER_ACCOUNT_IDS else "請檢查券商連線或重啟服務。")
                            )
                        ),
                    )
            except Exception:
                pass
        # R2-P3-3: Only trigger process-level supervised exit when Live (or single-engine mode) is wedged,
        # so a persistently hung Sim/IBKR account NEVER restarts Live every 10 minutes!
        exit_eligible = _is_monkeypatched_single_engine() or aid in LIVE_ACCOUNT_IDS
        if (
            exit_eligible
            and _supervised_exit_enabled()
            and _monitor_is_monitored_cache.get(aid, aid not in PAPER_ACCOUNT_IDS)
            and age_s >= _MONITOR_WEDGED_EXIT_SEC
        ):
            # R2-P2-2 & R3-P3-5: NEVER exit if an engaged in-memory emergency kill latch cannot be persisted safely!
            safe_to_exit = await _persist_all_engaged_kill_latches_before_exit(timeout_sec=3.0)
            if safe_to_exit:
                # R3-P3-5: Synchronous zero-await final sweep right before os._exit(75) in case a kill was pressed mid-await!
                final_engines = (
                    [(str(db.active_mode), engine)]
                    if _is_monkeypatched_single_engine()
                    else [(a.account_id, a.engine) for a in account_manager.iter_accounts()]
                )
                for _aid_f, eng_f in final_engines:
                    if eng_f._emergency_kill_latch:
                        if not eng_f.write_kill_latch_marker():
                            safe_to_exit = False
                            break
            if not safe_to_exit:
                actions.append(f"supervised_exit_blocked_kill_latch:{aid}:{step_name}")
                # R3-P3-4: Throttle blocked-exit alert to once every 10 minutes
                last_blk = _monitor_blocked_exit_alert_mono.get(aid, 0.0)
                if (now_mono - last_blk) >= 600.0:
                    _monitor_blocked_exit_alert_mono[aid] = now_mono
                    try:
                        tg_s = _get_cached_global_settings_fast()
                        if tg_s is not None:
                            enqueue_telegram_html(
                                tg_s,
                                f"{_account_badge_prefix(aid)}<b>[🚨 急停安全優先 · 已中止自動重啟]</b> 偵測到未寫入磁碟的緊急急停旗標，系統拒絕重啟以免遺失急停保護，請立即人工處理！",
                            )
                    except Exception:
                        pass
                continue
            logger.critical(
                "Watchdog triggering supervised process restart (exit 75) because %s:%s stayed wedged for %.0fs >= %.0fs",
                aid,
                step_name,
                age_s,
                _MONITOR_WEDGED_EXIT_SEC,
            )
            actions.append(f"supervised_exit:{aid}:{step_name}")
            os._exit(75)

    # 2) Respawn dead or stalled monitor coroutines (skipping stall checks during host-sleep grace)
    for acct_id in (
        "shioaji_live",
        "shioaji_tw_live",
        "shioaji_sim",
        "shioaji_tw_sim",
        "ibkr",
        "paper",
        "paper_tw",
    ):
        t = _monitor_tasks.get(acct_id)
        if t is None or t.done():
            logger.warning("Watchdog detected dead monitor for %s — respawning", acct_id)
            _spawn_supervised_monitor(acct_id)  # type: ignore[arg-type]
            actions.append(f"respawned_dead:{acct_id}")
            continue
        if in_sleep_grace:
            continue
        hb_m = _monitor_heartbeat_mono.get(acct_id)
        if hb_m is None:
            ref_wall = _monitor_heartbeats.get(acct_id) or _monitor_started_ts.get(acct_id)
            stall_age = (time.time() - ref_wall) if ref_wall is not None else 0.0
        else:
            stall_age = now_mono - hb_m
        if stall_age >= _MONITOR_WATCHDOG_STALL_SEC:
            stall_sec = int(stall_age)
            logger.critical(
                "Watchdog detected stalled monitor for %s (frozen %ds >= %ds) — cancelling & respawning!",
                acct_id,
                stall_sec,
                int(_MONITOR_WATCHDOG_STALL_SEC),
            )
            t.cancel()
            _monitor_last_errors[acct_id] = f"watchdog_restarted_after_stall_{stall_sec}s"
            _spawn_supervised_monitor(acct_id, force_replace=True)  # type: ignore[arg-type]
            actions.append(f"respawned_stalled:{acct_id}")
            try:
                tg_s = _get_cached_global_settings_fast()
                if tg_s is not None:
                    enqueue_telegram_html(
                        tg_s,
                        f"{_account_badge_prefix(acct_id)}<b>[🔧 監控看門狗自動恢復]</b> 偵測背景監控卡滯 {stall_sec} 秒，已自動重啟恢復盯盤{'' if acct_id in PAPER_ACCOUNT_IDS else '與對帳'}。",
                    )
            except Exception:
                pass
    return actions


async def _monitor_watchdog_loop() -> None:
    """Self-healing supervisor loop watching all account monitors, hung threads, and Telegram worker."""
    global _watchdog_resume_grace_until_mono
    prev_wake = time.monotonic()
    while not _monitor_shutdown:
        try:
            await asyncio.sleep(_MONITOR_WATCHDOG_INTERVAL_SEC)
            if _monitor_shutdown:
                break
            now_m = time.monotonic()
            # R1-P2-3: If watchdog itself slept far longer than its interval (host suspend/resume),
            # grant a 60s grace period so healthy monitors aren't falsely cancelled!
            if (now_m - prev_wake) > (_MONITOR_WATCHDOG_INTERVAL_SEC + 30.0):
                _watchdog_resume_grace_until_mono = now_m + 60.0
                for aid in ACCOUNT_IDS:
                    _touch_monitor_heartbeat(aid)
                logger.info(
                    "Watchdog detected %.0fs host sleep/suspend gap; granting 60s monitor grace window",
                    now_m - prev_wake,
                )
            prev_wake = now_m
            await _run_monitor_watchdog_once()
        except asyncio.CancelledError:
            raise
        except Exception:
            logger.exception("Unhandled error inside _monitor_watchdog_loop; continuing")


@asynccontextmanager
def _sync_twse_holiday_schedule_safe() -> None:
    import json as _json
    from datetime import datetime as _dt

    from .engine.market_hours import TW_TZ as _TW, fetch_twse_holiday_schedule, set_dynamic_twse_calendar
    from .engine.p0_guards import TWSE_CALENDAR_KV

    try:
        raw = db.get_config_kv(TWSE_CALENDAR_KV)
        store = _json.loads(raw) if raw else {}
    except Exception:
        store = {}
    this_year = _dt.now(_TW).year
    changed = False
    for yr in (this_year, this_year + 1):
        try:
            res = fetch_twse_holiday_schedule(yr)
        except Exception:
            res = None
        if not res:
            continue
        hol, so = res
        set_dynamic_twse_calendar(yr, hol, so)
        store[str(yr)] = {"holidays": sorted(d.isoformat() for d in hol), "settlement_only": sorted(d.isoformat() for d in so)}
        changed = True
    if changed:
        try:
            db.set_config_kv(TWSE_CALENDAR_KV, _json.dumps(store))
        except Exception:
            logger.exception("Failed persisting synced TWSE holiday schedule")


async def lifespan(_app: FastAPI):
    global _telegram_queue, _monitor_shutdown, _telegram_task, _watchdog_task
    _monitor_shutdown = False
    ws_manager.loop = asyncio.get_running_loop()
    _telegram_queue = asyncio.Queue(maxsize=200)
    _migrate_legacy_plaintext_pin()
    try:
        await _read_global_settings_offloop(timeout_sec=5.0)
        await _run_auth(_get_session_signing_key, timeout_sec=5.0)
    except Exception:
        pass
    # P1-1: NEVER block HTTP/API/kill-switch startup on slow remote broker logins!
    # Run only fast local Paper demo seeding at boot; each account's own supervised monitor immediately runs
    # its own `ensure_account_startup_recovered(acct_id)` on its dedicated executor (with automatic retry)!
    try:
        if _is_monkeypatched_single_engine():
            recovery_events = await asyncio.to_thread(engine.recover_on_startup)
            if recovery_events:
                logger.info("Startup recovery completed with %d event(s)", len(recovery_events))
                enqueue_telegram_events(recovery_events, account_id=db.active_mode)
            engine.seed_initial_demo_data_if_empty()
        else:
            await _run_in_account_step(
                "paper",
                "seed_paper",
                10.0,
                account_manager.get_account("paper").engine.seed_initial_demo_data_if_empty,
            )
    except Exception:
        logger.exception("Fast local startup init failed")
    _spawn_supervised_telegram_worker()
    # P0-1 / P0-2 / P1-1 / P1-6: Start all 7 independent supervised monitors immediately (US/TW Live first)!
    _monitor_tasks.clear()
    for acct_id in (
        "shioaji_live",
        "shioaji_tw_live",
        "shioaji_sim",
        "shioaji_tw_sim",
        "ibkr",
        "paper",
        "paper_tw",
    ):
        _spawn_supervised_monitor(acct_id)  # type: ignore[arg-type]
    _watchdog_task = asyncio.create_task(_monitor_watchdog_loop(), name="monitor-watchdog")
    # Wave 1 (6): free official TWSE holidaySchedule sync in the background (never blocks startup; failures keep
    # the persisted / static calendar and the live open-fact detector still catches unscheduled closures)
    if getattr(market_data, "enable_live_yahoo", False):
        threading.Thread(target=_sync_twse_holiday_schedule_safe, daemon=True, name="twse-calendar-sync").start()
    try:
        yield
    finally:
        _monitor_shutdown = True
        tasks_to_stop = list(_monitor_tasks.values())
        if _telegram_task is not None:
            tasks_to_stop.append(_telegram_task)
        if _watchdog_task is not None:
            tasks_to_stop.append(_watchdog_task)
        for t in tasks_to_stop:
            t.cancel()
        for t in tasks_to_stop:
            try:
                await t
            except asyncio.CancelledError:
                pass
        _monitor_tasks.clear()
        _monitor_started_ts.clear()
        _monitor_heartbeat_mono.clear()
        _monitor_hung_alert_mono.clear()
        _telegram_task = None
        _watchdog_task = None
        _reset_monitor_executors()
        if not _is_monkeypatched_single_engine():
            try:
                await asyncio.to_thread(account_manager.shutdown)
            except Exception:
                logger.exception("Error shutting down AccountManager")


app = FastAPI(title="GridTrader — 美股／台股寬網格工作站", version="1.0.0", lifespan=lifespan)


def _sanitize_json_value(val: Any) -> Any:
    if isinstance(val, str):
        return val.encode("utf-8", errors="replace").decode("utf-8")
    if isinstance(val, BaseException):
        return str(val).encode("utf-8", errors="replace").decode("utf-8")
    if isinstance(val, float) and not math.isfinite(val):
        return str(val)
    if isinstance(val, dict):
        return {
            (_sanitize_json_value(k) if isinstance(k, str) else k): _sanitize_json_value(v)
            for k, v in val.items()
        }
    if isinstance(val, (list, tuple)):
        return [_sanitize_json_value(v) for v in val]
    return val


@app.exception_handler(_WriteQueueFull)
async def _write_queue_full(_request: Request, exc: _WriteQueueFull):
    return JSONResponse(status_code=503, content={"detail": exc.detail, "definitely_unsent": True},
                        headers={"retry-after": "1"})


@app.exception_handler(RequestValidationError)
async def _safe_validation_exception_handler(_request: Request, exc: RequestValidationError):
    """P1-8 / R8 P2-1: Return ONLY safe (`type`, `loc`, `msg`) fields so neither `inf`/`nan`,
    lone surrogates, deep-nested `input`, nor sensitive PIN/secret payloads can cause 500 or leak!
    """
    detail = [
        _sanitize_json_value({k: e[k] for k in ("type", "loc", "msg") if k in e})
        for e in exc.errors()
    ]
    return JSONResponse(status_code=422, content={"detail": detail})

app.add_middleware(
    CORSMiddleware,
    allow_origin_regex=r"^(https?://(localhost|127\.0\.0\.1)(:\d+)?|capacitor://localhost)$",
    allow_credentials=True,
    allow_methods=["GET", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"],
    allow_headers=[
        "Content-Type",
        "X-Access-Pin",
        "X-Session-Token",
        "X-Account-Id",
        "X-Idempotency-Key",
    ],
    expose_headers=["X-Session-Invalid", "X-Order-Outcome"],
)


@app.middleware("http")
async def security_and_pin_guard(request: Request, call_next):
    """P1-5 / P1-18 / P2-2 / P2-8 / P2-9 / P2-10: Host allowlist (anti-DNS-rebinding) + CSRF Origin check + persistent session & atomic rate-limited PIN guard."""
    path = request.url.path
    if path.startswith("/api/"):
        host = (request.headers.get("Host") or "").strip().lower()
        # P2-2: Defend against DNS rebinding on BOTH GET and mutating /api/* endpoints!
        if host and not _is_allowed_host(host):
            return JSONResponse(status_code=403, content={"detail": f"拒絕未授權的 Host 標頭 ({host})"})

        # P2-10: Block cross-site browser CSRF requests on mutating methods (even when PIN is disabled!)
        if request.method in ("POST", "PUT", "PATCH", "DELETE"):
            origin = (request.headers.get("Origin") or "").strip()
            same_host = bool(host and origin.lower() in (f"http://{host}", f"https://{host}"))
            is_capacitor = origin.lower() == "capacitor://localhost"
            sec_fetch_site = (request.headers.get("Sec-Fetch-Site") or "").strip().lower()
            if sec_fetch_site == "cross-site" and not is_capacitor:
                return JSONResponse(status_code=403, content={"detail": "禁止跨站寫入請求 (CSRF blocked)"})
            if origin and not same_host and not _ALLOWED_ORIGIN_RE.match(origin):
                return JSONResponse(
                    status_code=403, content={"detail": f"拒絕未授權來源 ({origin}) 的寫入請求"}
                )

        if request.method == "OPTIONS":
            # Allow browser CORS preflights (which never carry PIN/Session headers) to reach CORSMiddleware
            # AFTER Host allowlist verification above.
            return await call_next(request)

        if path == "/api/internal/tunnel-status":
            if not _is_direct_loopback_request(request):
                return JSONResponse(status_code=403, content={"detail": "僅限本機直接查詢通道狀態"})
            return await call_next(request)

        if path not in ("/api/health", "/api/auth/verify"):
            # P2-3: Emergency kill routes authenticate from versioned cached settings FIRST (0ms, NEVER blocks on auth pool!)
            is_kill_route = path in ("/api/accounts/kill-all", "/api/kill-switch")
            settings = _get_cached_global_settings_fast() if is_kill_route else None
            if settings is None:
                try:
                    settings = await _read_global_settings_offloop(timeout_sec=5.0)
                except HTTPException as exc:
                    return JSONResponse(status_code=exc.status_code, content={"detail": exc.detail})
            if _has_pin_enabled(settings):
                # P2-8 / P2-1: Check persistent HMAC device session header FIRST (immune to CSRF, restarts, >30m idle, AND floods!).
                sess_tok = (request.headers.get("X-Session-Token") or "").strip()
                if sess_tok and _verify_device_session(settings, sess_tok):
                    return await call_next(request)
                had_invalid_session = bool(sess_tok)

                ip = _client_ip(request)
                provided = request.headers.get("X-Access-Pin", "").strip()
                # P1-5 / P1-18: If caller presents exact already-verified PIN proof, allow straight through
                # (NEVER locked out by attacker IP/global flood, and NEVER clears attacker failure counts!).
                if _is_pin_cached_valid(settings, provided):
                    resp = await call_next(request)
                    if had_invalid_session:
                        resp.headers["X-Session-Invalid"] = "1"
                    return resp

                # P2-9: Missing/empty X-Access-Pin returns 401 WITHOUT burning rate-limit quota!
                if not provided:
                    if _is_pin_rate_limited(ip):
                        return JSONResponse(
                            status_code=429,
                            content={"detail": "PIN 碼嘗試次數過多，請稍後再試"},
                        )
                    return JSONResponse(status_code=401, content={"detail": "需要輸入存取 PIN 碼"})

                # P1-18: Atomically reserve attempt BEFORE PBKDF2 so concurrent guesses cannot bypass limit!
                token_ts = _reserve_pin_attempt(ip)
                if token_ts is None:
                    return JSONResponse(
                        status_code=429,
                        content={"detail": "PIN 碼嘗試次數過多，請稍後再試"},
                    )
                try:
                    ok = await _run_auth(_verify_pin_value_cached, settings, provided)
                except HTTPException as exc:
                    return JSONResponse(status_code=exc.status_code, content={"detail": exc.detail})
                if not ok:
                    return JSONResponse(status_code=401, content={"detail": "需要輸入存取 PIN 碼"})
                _refund_pin_attempt_on_success(ip, token_ts)
                resp = await call_next(request)
                if had_invalid_session:
                    resp.headers["X-Session-Invalid"] = "1"
                return resp
    return await call_next(request)


# ---------- Health & Auth ----------


@app.get("/api/health")
async def health() -> dict[str, Any]:
    """P1-3 / P2-1 / P2-3: Unauthenticated health probe — runs on its OWN dedicated `_health_executor`
    (NEVER shares `_auth_executor` with PIN middleware!), NEVER exposes raw exception text, and accurately
    marks `monitor_healthy=False` on dead tasks, failed/timed-out ticks, OR stale heartbeats!
    """
    loop = asyncio.get_running_loop()
    s = _get_cached_global_settings_fast()
    if s is None:
        try:
            ver_h = _get_global_settings_cache_version()
            fut_s = loop.run_in_executor(_get_health_executor(), _global_db().get_settings)
            s = _cache_global_settings(
                await asyncio.wait_for(asyncio.shield(fut_s), timeout=1.5),
                expected_version=ver_h,
            )
        except Exception:
            s = AppSettings()

    single_mode = _is_monkeypatched_single_engine()
    active_id = db.active_mode if single_mode else account_manager.get_active_account_id()
    now_ts = time.time()
    monitor_tasks_info: dict[str, dict[str, Any]] = {}
    all_healthy = True

    def _collect_monitored_flags() -> dict[str, bool]:
        res_map: dict[str, bool] = {}
        for aid in ACCOUNT_IDS:
            if single_mode:
                res_map[aid] = aid == active_id
            elif aid in _monitor_is_monitored_cache:
                res_map[aid] = bool(_monitor_is_monitored_cache[aid])
            else:
                try:
                    res_map[aid] = account_manager.is_account_monitored(aid)
                except Exception:
                    res_map[aid] = aid not in PAPER_ACCOUNT_IDS
        return res_map

    try:
        fut_m = loop.run_in_executor(_get_health_executor(), _collect_monitored_flags)
        monitored_map = await asyncio.wait_for(asyncio.shield(fut_m), timeout=1.5)
    except Exception:
        monitored_map = {aid: (aid == active_id or aid not in PAPER_ACCOUNT_IDS) for aid in ACCOUNT_IDS}

    for aid in ACCOUNT_IDS:
        is_monitored = bool(monitored_map.get(aid, aid not in PAPER_ACCOUNT_IDS))
        t = _monitor_tasks.get(aid)
        alive = bool(t is not None and not t.done())
        hb = _monitor_heartbeats.get(aid)
        succ = _monitor_last_success_ts.get(aid)
        hb_age = round(max(now_ts - hb, 0.0), 1) if hb is not None else None
        succ_age = round(max(now_ts - succ, 0.0), 1) if succ is not None else None
        st_code = _monitor_status_code.get(aid, "idle" if not is_monitored else "starting")

        if is_monitored:
            started_ts = _monitor_started_ts.get(aid)
            if _monitor_tasks and not alive:
                st_code = "stopped"
                all_healthy = False
            elif st_code in ("error", "timeout", "stale", "hung"):
                all_healthy = False
            elif (
                (hb_age is not None and hb_age > _MONITOR_STALE_SEC)
                or (succ_age is not None and succ_age > _MONITOR_STALE_SEC)
                or (
                    succ is None
                    and started_ts is not None
                    and (now_ts - started_ts) > _MONITOR_STALE_SEC
                )
            ):
                st_code = "stale"
                all_healthy = False

        monitor_tasks_info[aid] = {
            "alive": alive,
            "monitored": is_monitored,
            "status": st_code,
            "last_tick_age_sec": hb_age,
            "last_success_age_sec": succ_age,
        }

    hung_steps = _collect_hung_inflight_steps()
    if any(monitored_map.get(str(hs["account_id"]), True) for hs in hung_steps):
        all_healthy = False

    return {
        "status": "ok" if all_healthy else "degraded",
        "app": "GridTrader",
        "has_pin": _has_pin_enabled(s),
        "broker_type": active_id,
        "active_account_id": active_id,
        "monitor_healthy": all_healthy,
        "telegram_worker_alive": bool(_telegram_task is not None and not _telegram_task.done()),
        "watchdog_alive": bool(_watchdog_task is not None and not _watchdog_task.done()),
        "hung_steps": hung_steps,
        "monitor_tasks": monitor_tasks_info,
    }


class PinVerifyRequest(StrictModel):
    pin: str


@app.post("/api/auth/verify")
async def verify_pin(req: PinVerifyRequest, request: Request) -> dict[str, Any]:
    ip = _client_ip(request)
    settings = await _read_global_settings_offloop(timeout_sec=5.0)
    if not _has_pin_enabled(settings):
        return {"ok": True}

    cand = (req.pin or "").strip()
    if _is_pin_cached_valid(settings, cand):
        tok = _issue_device_session(settings)
        return {"ok": True, "session_token": tok}
    if not cand:
        if _is_pin_rate_limited(ip):
            raise HTTPException(status_code=429, detail="PIN 碼錯誤次數過多，請稍後再試")
        raise HTTPException(status_code=401, detail="PIN 碼錯誤")

    token_ts = _reserve_pin_attempt(ip)
    if token_ts is None:
        raise HTTPException(status_code=429, detail="PIN 碼錯誤次數過多，請稍後再試")
    ok = await _run_auth(_verify_pin_value_cached, settings, cand)
    if ok:
        _refund_pin_attempt_on_success(ip, token_ts)
        tok = _issue_device_session(settings)
        return {"ok": True, "session_token": tok}
    raise HTTPException(status_code=401, detail="PIN 碼錯誤")


@app.get("/api/internal/tunnel-status")
async def internal_tunnel_status(request: Request) -> dict[str, Any]:
    """P2-5: Loopback-only diagnostic endpoint so start-public-tunnel.bat can verify
    whether an already-running Port 8000 server was started with GRIDTRADER_TRUST_CF_HEADER=1!
    """
    if not _is_direct_loopback_request(request):
        raise HTTPException(status_code=403, detail="僅限本機直接查詢通道狀態")

    def _read_status() -> dict[str, Any]:
        gdb = _global_db()
        s = _cache_global_settings(gdb.get_settings())
        return {
            "trust_cf_header": _trust_cf_header_enabled(),
            "has_pin": _has_pin_enabled(s),
            "pin_len": int(gdb.get_config_kv("access_pin_len") or 0),
        }

    return await _run_auth(_read_status, timeout_sec=5.0)


@app.post("/api/auth/session")
async def issue_or_renew_session() -> dict[str, Any]:
    """P2-4: Authenticated endpoint allowing pre-existing saved-PIN devices to upgrade to a
    persistent 30-day `X-Session-Token` AND allowing active sessions to seamlessly renew before expiry!
    """
    settings = await _read_global_settings_offloop(timeout_sec=5.0)
    if not _has_pin_enabled(settings):
        return {"ok": True, "session_token": "", "expires_at": 0}
    tok = _issue_device_session(settings) or ""
    exp = int(tok.split(".", 1)[0]) if tok and "." in tok else 0
    return {"ok": True, "session_token": tok, "expires_at": exp}


@app.post("/api/auth/ws-ticket")
def issue_ws_ticket() -> dict[str, str]:
    """Issue a short-lived single-use WebSocket ticket (authenticated by X-Access-Pin middleware)."""
    return {"ticket": _issue_ws_ticket()}


# ---------- Multi-Account Management ----------


@app.get("/api/accounts")
async def list_accounts() -> dict[str, Any]:
    if _is_monkeypatched_single_engine():
        def _single_list() -> dict[str, Any]:
            s = db.get_settings()
            pools, bots, _, manual_positions, _, etfs, corrupt_etfs = (
                db.get_portfolio_valuation_snapshot(fail_on_corrupt_bot_or_manual=True)
            )
            status = engine.broker.get_status()
            aid = db.active_mode
            is_paper_single = aid in PAPER_ACCOUNT_IDS
            mkt_single = account_market(aid)
            ccy_single = account_currency(aid)
            used_cost_fallback = False
            valuation_stale = False
            oldest_as_of: Optional[str] = None
            holdings_mv = 0.0
            for b in bots:
                if b.custom_etf_id:
                    continue  # valued per constituent below
                if b.total_shares > 0:
                    q, age_s = engine.broker.get_cached_quote_with_age(b.symbol)
                    if q is not None and engine._is_quote_usable_for_valuation(q):
                        holdings_mv += round(b.total_shares * float(q.price), 2)
                        if not is_paper_single:
                            if q.is_stale or (age_s is not None and age_s > 900.0):
                                valuation_stale = True
                            if q.timestamp and (oldest_as_of is None or q.timestamp < oldest_as_of):
                                oldest_as_of = q.timestamp
                    else:
                        holdings_mv += round(b.total_shares * float(b.avg_cost), 2)
                        used_cost_fallback = True
            for mp in manual_positions:
                if mp.shares > 0:
                    q, age_s = engine.broker.get_cached_quote_with_age(mp.symbol)
                    if q is not None and engine._is_quote_usable_for_valuation(q):
                        holdings_mv += round(mp.shares * float(q.price), 2)
                        if not is_paper_single:
                            if q.is_stale or (age_s is not None and age_s > 900.0):
                                valuation_stale = True
                            if q.timestamp and (oldest_as_of is None or q.timestamp < oldest_as_of):
                                oldest_as_of = q.timestamp
                    else:
                        holdings_mv += round(mp.shares * float(mp.avg_cost), 2)
                        used_cost_fallback = True
            for rows in [e.constituents for e in etfs] + [b.etf_constituents for b in bots]:
                for c in rows:
                    if c.shares > 0:
                        q, age_s = engine.broker.get_cached_quote_with_age(c.symbol)
                        if q is not None and engine._is_quote_usable_for_valuation(q):
                            holdings_mv += round(c.shares * float(q.price), 2)
                            if not is_paper_single:
                                if q.is_stale or (age_s is not None and age_s > 900.0):
                                    valuation_stale = True
                                if q.timestamp and (oldest_as_of is None or q.timestamp < oldest_as_of):
                                    oldest_as_of = q.timestamp
                        else:
                            holdings_mv += (
                                round(float(c.total_cost_basis), 2)
                                if c.total_cost_basis > 0
                                else round(c.shares * float(c.avg_cost), 2)
                            )
                            used_cost_fallback = True
            holdings_mv = round(holdings_mv, 2)
            net_worth = round(
                pools.emergency_cash_usd
                + pools.broker_cash_usd
                + pools.sgov_parked_usd
                + pools.skimmed_cash_pool_usd
                + holdings_mv,
                2,
            )
            fx_single = float(engine.market_data.get_usd_twd_rate() or 32.5)
            usd_div = fx_single if (ccy_single == "TWD" and fx_single > 0) else 1.0
            pos_cnt = (
                sum(1 for b in bots if b.total_shares > 0)
                + sum(1 for m in manual_positions if m.shares > 0)
                + sum(1 for e in etfs for c in e.constituents if c.shares > 0)
            )
            has_creds = bool(is_paper_single or (s.shioaji_api_key and s.shioaji_secret_key))
            single_accts = [
                {
                    "account_id": aid,
                    "label": engine.get_account_display_label(s),
                    "default_label": DEFAULT_ACCOUNT_LABELS.get(aid, aid),
                    "broker_type": aid,
                    "market": mkt_single,
                    "currency": ccy_single,
                    "is_active": True,
                    "is_live": aid in LIVE_ACCOUNT_IDS,
                    "is_paper": is_paper_single,
                    "is_simulation": aid in SIMULATION_ACCOUNT_IDS,
                    "is_monitored_in_background": False,
                    "kill_switch": bool(s.kill_switch),
                    "has_credentials": has_creds,
                    "connected": bool(status.connected),
                    "broker_healthy": bool(engine.broker.is_healthy()),
                    "broker_account_id": status.account_id or "",
                    "broker_message": status.message or "",
                    "subscribed_count": int(getattr(status, "subscribed_count", 0) or 0),
                    "subscription_limit": int(getattr(status, "subscription_limit", 150) or 150),
                    "usage_bytes": getattr(status, "usage_bytes", None),
                    "usage_limit_bytes": getattr(status, "usage_limit_bytes", None),
                    "usage_remaining_bytes": getattr(status, "usage_remaining_bytes", None),
                    "usage_connections": getattr(status, "usage_connections", None),
                    "broker_cash_native": round(pools.broker_cash_usd, 2),
                    "emergency_cash_native": round(pools.emergency_cash_usd, 2),
                    "skimmed_cash_pool_native": round(pools.skimmed_cash_pool_usd, 2),
                    "sgov_parked_native": round(pools.sgov_parked_usd, 2),
                    "holdings_value_native": holdings_mv,
                    "net_worth_native": net_worth,
                    "broker_cash_usd": round(pools.broker_cash_usd / usd_div, 2),
                    "emergency_cash_usd": round(pools.emergency_cash_usd / usd_div, 2),
                    "skimmed_cash_pool_usd": round(pools.skimmed_cash_pool_usd / usd_div, 2),
                    "sgov_parked_usd": round(pools.sgov_parked_usd / usd_div, 2),
                    "holdings_value_usd": round(holdings_mv / usd_div, 2),
                    "net_worth_usd": round(net_worth / usd_div, 2),
                    "valuation_uses_cost_fallback": used_cost_fallback,
                    "valuation_stale": valuation_stale,
                    "valuation_as_of": oldest_as_of,
                    "balance_unconfirmed": is_pools_unconfirmed(
                        pools,
                        is_simulation=aid in SIMULATION_ACCOUNT_IDS,
                        positions_count=pos_cnt,
                        has_credentials=has_creds,
                    ),
                    "corrupt_etfs_count": len(corrupt_etfs),
                    "valuation_incomplete": bool(corrupt_etfs),
                    "bots_count": len(bots),
                    "active_bots_count": sum(1 for b in bots if not b.is_paused and b.status != "paused"),
                    "custom_etfs_count": len(etfs),
                    "positions_count": pos_cnt,
                    "open_orders_count": len(db.list_open_orders()),
                    "needs_review_count": len(db.list_needs_review_orders()),
                    "pending_signals_count": 0,
                    "queued_compensation_count": sum(
                        1 for c in db.list_compensation_orders() if c.status in ("queued", "resting_limit")
                    ),
                    "reconciliation_status": str(engine._last_reconciliation.get("status") or ""),
                    "db_file": db.get_ledger_filename(),
                }
            ]
            return {
                "active_account_id": aid,
                "accounts": single_accts,
                "global_live_summary": AccountManager.build_global_live_summary_from_accounts(
                    single_accts,
                    all_account_ids=(aid,),
                    usd_twd_rate=engine.market_data.get_usd_twd_rate(),
                ),
            }
        return await _run_meta(_single_list)

    def _load_accounts_bundle() -> tuple[list[dict[str, Any]], bool]:
        # P2-2: Parallel per-account bounded summary (2.0s per account) so ONE locked DB NEVER stalls GET /api/accounts!
        accts = account_manager.list_accounts_summary(per_account_timeout_sec=2.0)
        try:
            legacy_flag = (
                _global_db().get_config_kv("legacy_credentials_need_assignment") == "1"
            )
        except Exception:
            legacy_flag = False
        return accts, legacy_flag

    # R2 P3-9 & P3-10: Coalesce concurrent `GET /api/accounts` bursts at the SAME mutation version
    # (prevents 503 storms when 6-10 tabs refresh simultaneously!) while guaranteeing post-mutation
    # refreshes (save pools / kill-switch / account switch) NEVER join a pre-mutation read!
    loop = asyncio.get_running_loop()
    active_aid_now = account_manager.get_active_account_id()
    with _http_inflight_lock:
        all_ver_tuple = tuple(_account_mutation_versions.get(a, 0) for a in ACCOUNT_IDS)
        ckey_accts = (id(loop), all_ver_tuple, active_aid_now)
        existing_accts_fut = _accounts_list_coalesce.get(ckey_accts)
        if existing_accts_fut is not None and not existing_accts_fut.done():
            accts_fut = existing_accts_fut
        else:
            accts_fut = asyncio.ensure_future(_run_meta(_load_accounts_bundle, timeout_sec=6.0))
            _accounts_list_coalesce[ckey_accts] = accts_fut

            def _clear_accts_coalesce(_f: asyncio.Future, _ck: tuple[Any, ...] = ckey_accts) -> None:
                with _http_inflight_lock:
                    if _accounts_list_coalesce.get(_ck) is _f:
                        _accounts_list_coalesce.pop(_ck, None)

            accts_fut.add_done_callback(_clear_accts_coalesce)

    try:
        raw_accounts, legacy_flag = await asyncio.wait_for(asyncio.shield(accts_fut), timeout=6.5)
    except asyncio.TimeoutError as exc:
        raise HTTPException(status_code=503, detail="帳號清單查詢逾時，請稍後重試") from exc
    # Copy dicts per caller so attaching monitor diagnostics never mutates a shared list concurrently
    accounts = [dict(item) for item in raw_accounts]
    # P1-3: Attach detailed monitor diagnostics ONLY on authenticated `/api/accounts` (never unauthenticated `/api/health`)!
    for item in accounts:
        aid = item.get("account_id")
        if aid:
            item["monitor_status"] = _monitor_status_code.get(aid, "starting")
            item["monitor_last_error"] = _monitor_last_errors.get(aid, "")
            if item.get("label"):
                _cache_account_label(aid, str(item["label"]))
    return {
        "active_account_id": account_manager.get_active_account_id(),
        "legacy_credentials_need_assignment": legacy_flag,
        "accounts": accounts,
        "global_live_summary": AccountManager.build_global_live_summary_from_accounts(
            accounts,
            all_account_ids=ACCOUNT_IDS,
            usd_twd_rate=account_manager.get_cached_usd_twd_rate(),
        ),
    }


class SwitchAccountRequest(StrictModel):
    account_id: BrokerType
    confirm_live_switch: bool = False


@app.post("/api/accounts/switch")
async def switch_account(req: SwitchAccountRequest, request: Request) -> dict[str, Any]:
    if _is_monkeypatched_single_engine():
        try:
            await _run_account_http(
                req.account_id,
                engine.apply_settings_atomic,
                {"broker_type": req.account_id},
                bool(req.confirm_live_switch),
            )
        except (ValueError, ValidationError, SecretsDecryptError, RuntimeError) as exc:
            raise HTTPException(status_code=400, detail=str(exc))
        await ws_manager.broadcast({"type": "refresh", "account_id": req.account_id, "account_switched": True})
        return {"ok": True, "active_account_id": req.account_id}

    caller_id = (request.headers.get("X-Account-Id") or "").strip() or None
    if caller_id is not None and caller_id not in ACCOUNT_IDS:
        raise HTTPException(
            status_code=400,
            detail=f"未知的帳號標頭 X-Account-Id ({caller_id})，有效帳號：{', '.join(ACCOUNT_IDS)}",
        )
    try:
        # P1-1: Run switch on the TARGET account's own HTTP executor so hung sim NEVER blocks switching to Live!
        res = await _run_account_http(
            req.account_id,
            account_manager.switch_account,
            req.account_id,
            bool(req.confirm_live_switch),
            caller_id,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    _sync_active_globals()
    _bump_account_mutation_version(None)
    await ws_manager.broadcast(
        {"type": "refresh", "account_id": req.account_id, "account_switched": True}
    )
    return res


class CopyShioajiCredentialsRequest(StrictModel):
    source_account_id: BrokerType
    target_account_id: BrokerType
    confirm_cross_tier: bool = False


@app.post("/api/accounts/copy-shioaji-credentials")
async def copy_shioaji_credentials(
    req: CopyShioajiCredentialsRequest, request: Request
) -> dict[str, Any]:
    """Copy Shioaji API key/secret/CA credentials between Shioaji accounts.
    Cross-tier (`sim <-> live`) copy requires explicit `confirm_cross_tier=True`.
    NEVER returns secret values!
    """
    if _is_monkeypatched_single_engine():
        raise HTTPException(status_code=400, detail="單帳號測試模式不支援跨帳號憑證複製")
    try:
        res = await _run_account_http_mutation(
            req.target_account_id,
            lambda: account_manager.copy_shioaji_credentials(
                req.source_account_id,
                req.target_account_id,
                allow_cross_tier=bool(req.confirm_cross_tier),
            ),
            unknown_outcome_on_timeout=False,
        )
    except (ValueError, SecretsDecryptError, RuntimeError) as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    _bump_account_mutation_version(req.target_account_id)
    await ws_manager.broadcast({"type": "refresh", "account_id": req.target_account_id})
    return res


class KillAllAccountsRequest(StrictModel):
    include_paper: bool = False


@app.post("/api/accounts/kill-all")
async def kill_all_accounts(req: KillAllAccountsRequest) -> dict[str, Any]:
    """P0-1 / P1-2: Runs on the strictly reserved `_kill_executor` so even 100% exhaustion of all other
    executors or a hung sim broker can NEVER block emergency kill-all!
    """
    loop = asyncio.get_running_loop()
    if _is_monkeypatched_single_engine():
        def _toggle_single() -> dict[str, Any]:
            engine.set_emergency_kill_latch(True)
            with engine._engine_lock:
                s = db.get_settings()
                s.kill_switch = True
                db.save_settings(s)
                summary = engine.emergency_cancel_all_open_orders("跨帳號一鍵緊急全停")
                return {
                    "ok": True,
                    "include_paper": req.include_paper,
                    "total_cancelled": summary.get("cancelled", 0),
                    "total_cancel_pending": summary.get("cancel_pending", 0),
                    "total_failed": summary.get("failed", 0),
                    "failed_persist_accounts": [],
                    "errors": {},
                    "accounts": {db.active_mode: {"kill_switch": True, "kill_switch_persisted": True, **summary}},
                }
        res = await loop.run_in_executor(_get_kill_executor(), _toggle_single)
    else:
        res = await loop.run_in_executor(
            _get_kill_executor(), account_manager.kill_all_accounts, bool(req.include_paper)
        )
    _bump_account_mutation_version(None)

    scope_txt = f"全部 {len(ACCOUNT_IDS)} 個帳號（含紙上模擬）" if req.include_paper else "所有券商實盤／模擬帳號"
    errors_map = res.get("errors") or {}
    failed_persist = res.get("failed_persist_accounts") or []
    lines = [
        (
            f"<b>[⚠️ 跨帳號緊急全停部分異常]</b> 範圍：{esc(scope_txt)}"
            if (not res.get("ok") or errors_map or failed_persist)
            else f"<b>[🛑 跨帳號一鍵緊急全停已啟動]</b> 範圍：{esc(scope_txt)}"
        ),
        f"合計已撤 {res.get('total_cancelled', 0)} 筆、撤單確認中 {res.get('total_cancel_pending', 0)} 筆、失敗 {res.get('total_failed', 0)} 筆",
    ]
    if failed_persist:
        lines.append(
            f"❗ 以下帳號急停旗標未成功寫入資料庫（已啟用記憶體緊急鎖阻斷新單，背景持續重試寫入，請立即檢查磁碟／SQLite）：{esc(', '.join(failed_persist))}"
        )
    for aid, emsg in errors_map.items():
        lines.append(f"• {esc(aid)}：{esc(emsg)}")
    try:
        tg_settings = await _read_global_settings_offloop(timeout_sec=3.0)
    except Exception:
        tg_settings = _get_cached_global_settings_fast() or AppSettings()
    enqueue_telegram_html(tg_settings, "\n".join(lines))
    await ws_manager.broadcast({"type": "refresh"})
    return res


# ---------- Dashboard & Market Data ----------


def _live_row_from_dashboard_snapshot(aid: BrokerType, snap: dict[str, Any]) -> dict[str, Any]:
    recon = snap.get("reconciliation") or {}
    corrupt_bots_cnt = int(recon.get("corrupt_bots_count") or 0)
    corrupt_manual_cnt = int(recon.get("corrupt_manual_positions_count") or 0)
    corrupt_etfs_cnt = int(recon.get("corrupt_custom_etfs_count") or 0)
    hard_corrupt = corrupt_bots_cnt > 0 or corrupt_manual_cnt > 0
    summ = snap.get("summary") or {}
    pools_d = snap.get("pools") or {}
    acct_d = snap.get("account") or {}
    settings_d = snap.get("settings") or {}
    mkt = account_market(aid)
    ccy = account_currency(aid)
    fx_val = float(summ.get("usd_twd_rate") or 32.5)
    usd_div = fx_val if (ccy == "TWD" and fx_val > 0) else 1.0
    nw_native = None if hard_corrupt else summ.get("total_net_worth_usd")
    mv_native = None if hard_corrupt else summ.get("total_holdings_value_usd")
    bc_native = float(pools_d.get("broker_cash_usd", 0.0) or 0.0)
    em_native = float(pools_d.get("emergency_cash_usd", 0.0) or 0.0)
    sk_native = float(pools_d.get("skimmed_cash_pool_usd", 0.0) or 0.0)
    sg_native = float(pools_d.get("sgov_parked_usd", 0.0) or 0.0)
    row: dict[str, Any] = {
        "account_id": aid,
        "label": acct_d.get("label") or DEFAULT_ACCOUNT_LABELS.get(aid, aid),
        "market": mkt,
        "currency": ccy,
        "is_live": aid in LIVE_ACCOUNT_IDS,
        "is_simulation": aid in SIMULATION_ACCOUNT_IDS,
        "connected": bool((snap.get("broker") or {}).get("connected")),
        # Secrets are already masked in the snapshot; only their presence matters here
        "has_credentials": bool(
            aid in PAPER_ACCOUNT_IDS
            or (settings_d.get("shioaji_api_key") and settings_d.get("shioaji_secret_key"))
        ),
        "kill_switch": bool(settings_d.get("kill_switch")),
        "positions_count": (
            sum(1 for b in snap.get("bots") or [] if int(b.get("total_shares") or 0) > 0)
            + sum(1 for m in snap.get("manual_positions") or [] if int(m.get("shares") or 0) > 0)
            + sum(
                1
                for e in snap.get("custom_etfs") or []
                for c in e.get("constituents") or []
                if int(c.get("shares") or 0) > 0
            )
        ),
        "active_bots_count": int(summ.get("active_bots_count") or 0),
        "open_orders_count": int(summ.get("open_orders_count") or 0),
        "net_worth_native": nw_native,
        "holdings_value_native": mv_native,
        "broker_cash_native": round(bc_native, 2),
        "emergency_cash_native": round(em_native, 2),
        "skimmed_cash_pool_native": round(sk_native, 2),
        "sgov_parked_native": round(sg_native, 2),
        "net_worth_usd": None if nw_native is None else round(float(nw_native) / usd_div, 2),
        "holdings_value_usd": None if mv_native is None else round(float(mv_native) / usd_div, 2),
        "broker_cash_usd": round(bc_native / usd_div, 2),
        "emergency_cash_usd": round(em_native / usd_div, 2),
        "skimmed_cash_pool_usd": round(sk_native / usd_div, 2),
        "sgov_parked_usd": round(sg_native / usd_div, 2),
        "valuation_uses_cost_fallback": bool(summ.get("valuation_uses_cost_fallback")),
        "valuation_stale": bool(summ.get("valuation_stale")),
        "valuation_as_of": summ.get("valuation_as_of"),
        "balance_unconfirmed": bool(summ.get("balance_unconfirmed")),
        "corrupt_etfs_count": corrupt_etfs_cnt,
        "valuation_incomplete": bool(hard_corrupt or corrupt_etfs_cnt > 0),
    }
    if hard_corrupt:
        parts = []
        if corrupt_bots_cnt > 0:
            parts.append(f"{corrupt_bots_cnt} 筆機器人")
        if corrupt_manual_cnt > 0:
            parts.append(f"{corrupt_manual_cnt} 筆手動現股")
        row["summary_error"] = f"偵測到 {'、'.join(parts)}帳本異常"
    return row


def _apply_live_combined_total_capital(
    aid: BrokerType, snap: dict[str, Any]
) -> dict[str, Any]:
    """For live accounts, derive `pools.total_capital_usd` directly from TW + US combined live net worth."""
    if aid not in LIVE_ACCOUNT_IDS:
        return snap
    gls = snap.get("global_live_summary")
    pools = snap.get("pools")
    if not isinstance(gls, dict) or not isinstance(pools, dict):
        return snap
    if gls.get("degraded") or gls.get("total_net_worth_usd") is None:
        return snap
    val = (
        gls.get("total_net_worth_twd")
        if account_currency(aid) == "TWD" and gls.get("total_net_worth_twd") is not None
        else gls.get("total_net_worth_usd")
    )
    if val is None:
        return snap
    pools_copy = dict(pools)
    pools_copy["total_capital_usd"] = round(float(val), 2)
    snap["pools"] = pools_copy
    return snap


@app.get("/api/dashboard")
async def get_dashboard(request: Request) -> dict[str, Any]:
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    raw_snap = await _run_account_http_read(
        aid, acct_engine.get_dashboard_snapshot, coalesce_key="dashboard"
    )
    snap = dict(raw_snap)
    if _is_monkeypatched_single_engine():
        single_row = _live_row_from_dashboard_snapshot(aid, snap)
        snap["global_live_summary"] = AccountManager.build_global_live_summary_from_accounts(
            [single_row],
            all_account_ids=(aid,),
            usd_twd_rate=float((snap.get("summary") or {}).get("usd_twd_rate") or 32.5),
        )
        return _apply_live_combined_total_capital(aid, snap)

    precomputed_live: dict[BrokerType, dict[str, Any]] = {}
    if aid in LIVE_ACCOUNT_IDS:
        precomputed_live[aid] = _live_row_from_dashboard_snapshot(aid, snap)

    try:
        if all(lid in precomputed_live for lid in LIVE_ACCOUNT_IDS):
            snap["global_live_summary"] = AccountManager.build_global_live_summary_from_accounts(
                [precomputed_live[lid] for lid in ACCOUNT_IDS if lid in LIVE_ACCOUNT_IDS],
                all_account_ids=ACCOUNT_IDS,
                usd_twd_rate=account_manager.get_cached_usd_twd_rate(),
            )
        else:
            snap["global_live_summary"] = await _get_global_live_summary_coalesced(
                per_account_timeout_sec=2.0,
                timeout_sec=5.0,
            )
    except Exception as exc:
        logger.warning("Failed attaching global_live_summary to dashboard (%s): %s", aid, exc)
        err_msg = f"實盤帳本讀取逾時或異常：{exc}"
        fx_fallback = account_manager.get_cached_usd_twd_rate()
        snap["global_live_summary"] = {
            "total_net_worth_usd": None,
            "total_net_worth_twd": None,
            "us_live_net_worth_usd": None,
            "tw_live_net_worth_twd": None,
            "total_holdings_value_usd": None,
            "broker_cash_usd": None,
            "emergency_cash_usd": None,
            "skimmed_cash_pool_usd": None,
            "sgov_parked_usd": None,
            "usd_twd_rate": fx_fallback,
            "accounts_count": len(LIVE_ACCOUNT_IDS),
            "included_account_ids": [lid for lid in ACCOUNT_IDS if lid in LIVE_ACCOUNT_IDS],
            "excluded_simulation_account_ids": [sid for sid in ACCOUNT_IDS if sid in SIMULATION_ACCOUNT_IDS],
            "excluded_non_live_account_ids": [
                nid for nid in ACCOUNT_IDS if nid not in LIVE_ACCOUNT_IDS and nid not in SIMULATION_ACCOUNT_IDS
            ],
            "valuation_uses_cost_fallback": False,
            "valuation_stale": False,
            "valuation_as_of": None,
            "balance_unconfirmed": False,
            "degraded": True,
            "degraded_reason": err_msg,
            # The live account being viewed was read fine; only the others are unknown
            "live_accounts": AccountManager.build_live_account_breakdown(
                [
                    precomputed_live.get(lid)
                    or account_manager._build_fallback_summary(lid, err_msg, try_read_kill_flag=False)
                    for lid in ACCOUNT_IDS
                    if lid in LIVE_ACCOUNT_IDS
                ],
                eff_fx=fx_fallback,
                total_net_worth_usd=None,
            ),
        }
    return _apply_live_combined_total_capital(aid, snap)


@app.get("/api/watchlist")
async def get_watchlist(request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    items = await _run_account_http_read(
        acct_db.active_mode, acct_engine.get_watchlist, coalesce_key="watchlist"
    )
    return [i.model_dump() for i in items]


KBAR_MAX_DAYS = 10_000


def _validate_kbar_range(range_key: Optional[str]) -> Optional[str]:
    """Validate optional long-range chart key (`1m`/`3m`/`6m`/`1y`/`3y`/`5y`/`10y`/`max`)."""
    if range_key is None or not str(range_key).strip():
        return None
    rk = str(range_key).strip().lower()
    if rk == "all":
        rk = "max"
    if rk not in VALID_RANGE_KEYS:
        raise HTTPException(status_code=400, detail=f"無效的 K 線區間：{range_key}")
    return rk


def _kbar_read_timeout(days: int, range_key: Optional[str]) -> Optional[float]:
    """Long-range first loads may fetch years of free history once (then served from persistent cache)."""
    if range_key in ("3y", "5y", "10y", "max") or int(days) > 450:
        return 30.0
    return None


@app.get("/api/market/kbars/{symbol}")
async def get_kbars(
    symbol: str,
    request: Request,
    days: int = Query(default=120, ge=30, le=KBAR_MAX_DAYS),
    range_key: Optional[str] = Query(default=None, alias="range"),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    sym = symbol.upper().strip()
    if not SYMBOL_RE.match(sym):
        raise HTTPException(status_code=400, detail="無效的標的代號格式")
    rk = _validate_kbar_range(range_key)

    return await _run_account_http_read(
        acct_db.active_mode,
        lambda: acct_engine.get_symbol_kbars_payload(sym, days, range_key=rk),
        coalesce_key=f"kbars:{sym}:{days}:{rk or ''}",
        timeout_sec=_kbar_read_timeout(days, rk),
    )


class SimulatePriceRequest(StrictModel):
    symbol: str
    price: Optional[float] = None  # None clears override (allowed in any mode)


@app.post("/api/market/simulate")
async def simulate_price(req: SimulatePriceRequest, request: Request) -> dict[str, Any]:
    """Paper-mode ONLY price override helper; clearing (price=None) is allowed in any mode."""
    acct_db, acct_engine, acct_md = _resolve_account(request)
    aid = acct_db.active_mode
    sym = req.symbol.upper().strip()
    if not SYMBOL_RE.match(sym):
        raise HTTPException(status_code=400, detail="無效的標的代號格式")

    def _on_late_sim(late_res: Any) -> None:
        if isinstance(late_res, tuple) and len(late_res) >= 2 and isinstance(late_res[1], list) and late_res[1]:
            enqueue_telegram_events(
                late_res[1],
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
            ws_manager.broadcast_threadsafe(
                {"type": "refresh", "account_id": aid, "events": late_res[1]}
            )
        else:
            ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    if req.price is None:
        def _clear_and_eval():
            check_mutation_cancelled("simulate_price_clear")
            etf = acct_engine.find_custom_etf_by_ticker(sym) if acct_md.allow_overrides else None
            if etf:
                q = acct_engine.simulate_custom_etf_nav(etf, None)
            else:
                q = acct_md.clear_override(sym) if acct_md.allow_overrides else acct_engine.broker.get_quote(sym)
            evs = acct_engine.evaluate_all_bots() if acct_engine.broker.broker_type in PAPER_ACCOUNT_IDS else []
            snap = acct_engine.get_dashboard_snapshot()
            return q, evs, snap

        quote, events, snapshot = await _run_account_http_mutation(
            aid, _clear_and_eval, on_late_result=_on_late_sim, unknown_outcome_on_timeout=False
        )
    else:
        if acct_engine.broker.broker_type not in PAPER_ACCOUNT_IDS or not acct_md.allow_overrides:
            raise HTTPException(
                status_code=403,
                detail="模擬調價僅限紙上模擬（Paper）帳號使用；永豐模擬／實盤與 IBKR 帳號使用真實行情，已鎖定禁止覆寫報價",
            )
        if not math.isfinite(req.price) or req.price <= 0:
            raise HTTPException(status_code=400, detail="模擬價格必須大於 0")

        def _set_and_eval():
            check_mutation_cancelled("simulate_price_set")
            etf = acct_engine.find_custom_etf_by_ticker(sym)
            q = acct_engine.simulate_custom_etf_nav(etf, req.price) if etf else acct_md.set_override(sym, req.price)
            evs = acct_engine.evaluate_all_bots()
            snap = acct_engine.get_dashboard_snapshot()
            return q, evs, snap

        try:
            quote, events, snapshot = await _run_account_http_mutation(
                aid, _set_and_eval, on_late_result=_on_late_sim, unknown_outcome_on_timeout=False
            )
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc))

    if events:
        enqueue_telegram_events(
            events,
            account_id=aid,
            account_label=_get_cached_account_label(aid),
        )
    await ws_manager.broadcast(
        {"type": "refresh", "account_id": aid, "events": events}
    )
    return {"quote": quote.model_dump(), "events": events, "dashboard": snapshot}


# ---------- Bots ----------


@app.post("/api/bots/preview")
async def preview_bot(req: PreviewBotRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        return await _run_account_http_read(acct_db.active_mode, acct_engine.preview_bot, req)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/bots")
async def create_bot(req: CreateBotRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)

    def _on_late_bot(_bot: Any) -> None:
        ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    try:
        bot = await _run_account_http_mutation(
            aid,
            acct_engine.create_bot,
            req,
            idem_key,
            idempotency_key=idem_key,
            on_late_result=_on_late_bot,
            unknown_outcome_on_timeout=True,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return bot.model_dump()


@app.patch("/api/bots/{bot_id}")
async def update_bot(bot_id: str, req: UpdateBotRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        bot = await _run_account_http(acct_db.active_mode, acct_engine.update_bot, bot_id, req)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if not bot:
        raise HTTPException(status_code=404, detail="找不到該機器人")
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return bot.model_dump()


class ToggleBotRequest(StrictModel):
    paused: Optional[bool] = None


@app.post("/api/bots/{bot_id}/toggle")
async def toggle_bot(
    bot_id: str,
    request: Request,
    req: Optional[ToggleBotRequest] = Body(default=None),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    paused_target = req.paused if req is not None else None
    try:
        bot = await _run_account_http_mutation(
            acct_db.active_mode,
            acct_engine.toggle_bot_pause,
            bot_id,
            paused_target,
            unknown_outcome_on_timeout=False,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if not bot:
        raise HTTPException(status_code=404, detail="找不到該機器人")
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return bot.model_dump()


@app.delete("/api/bots/{bot_id}")
async def delete_bot(
    bot_id: str,
    request: Request,
    transfer_shares_to_manual: bool = Query(default=False),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        ok = await _run_account_http(
            acct_db.active_mode, acct_engine.delete_bot, bot_id, transfer_shares_to_manual
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if not ok:
        raise HTTPException(status_code=404, detail="找不到該機器人")
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return {"deleted": True}


class ManualOrderRequest(StrictModel):
    action: Literal["BUY", "SELL", "buy", "sell"]
    quantity: Optional[int] = Field(default=None, gt=0)
    sell_ratio_pct: Optional[float] = Field(default=None, gt=0, le=100)  # Custom ETF bots
    budget_usd: Optional[float] = Field(default=None, gt=0, le=100_000_000)  # Custom ETF bots
    idempotency_key: Optional[str] = Field(default=None, max_length=128)


@app.post("/api/bots/{bot_id}/manual-order")
async def manual_order(bot_id: str, req: ManualOrderRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)

    def _notify_manual(result: Any) -> None:
        if (isinstance(result, dict) and result.get("event")
                and not result.get("idempotent_replay") and not result.get("_notified")):
            enqueue_telegram_events(
                [result], account_id=aid, account_label=_get_cached_account_label(aid)
            )

    def _on_late_manual(late_res: Any) -> None:
        _notify_manual(late_res)
        ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    etf_args = req.model_dump(include={"sell_ratio_pct", "budget_usd"}, exclude_none=True)

    def _place() -> Any:
        return acct_engine.place_manual_bot_order(bot_id, req.action.upper(), req.quantity, idem_key, **etf_args)

    try:
        res = await _run_account_http_mutation(
            aid,
            _place,
            idempotency_key=idem_key,
            on_late_result=_on_late_manual,
            unknown_outcome_on_timeout=True,
        )
        _notify_manual(res)
        await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        # P2-8 / P1-4: Do NOT return HTTP 200 when broker is offline, order rejected, or submission state unknown!
        if isinstance(res, dict):
            ev_name = res.get("event")
            if any(spot_receipt.uncertain_leg(leg) for leg in res.get("split_results") or [] if isinstance(leg, dict)):
                res = {**res, "unknown": True, "event": "order_unknown"}
            if spot_receipt.uncertain_leg(res):
                detail_msg = (res.get("message") or res.get("reason") or (res.get("order") or {}).get("note")
                              or "請先核對歷史委託，切勿重複送單")
                if "不明" not in detail_msg:
                    prefix = "自組 ETF 委託狀態不明" if res.get("etf_basket") else "委託結果不明"
                    detail_msg = f"{prefix}：{detail_msg}"
                return JSONResponse(status_code=400, content={**res, "detail": detail_msg},
                                    headers={"X-Order-Outcome": "unknown"})
            if ev_name in ("broker_unhealthy_alert", "broker_unhealthy_suppressed"):
                raise HTTPException(
                    status_code=503,
                    detail=res.get("message") or "券商連線異常或降級中，未送出委託",
                )
            if ev_name in ("order_rejected", "blocked_kill_switch", "buy_blocked_insufficient_cash"):
                detail_msg = (
                    res.get("message")
                    or res.get("reason")
                    or (res.get("order") or {}).get("note")
                    or "委託未成功送出，請檢查歷史委託"
                )
                raise HTTPException(status_code=400, detail=detail_msg)
        return res
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


# ---------- Direct Manual Spot Trading ----------


@app.post("/api/spot/preview")
async def preview_spot(req: SpotOrderRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        return await _run_account_http_read(acct_db.active_mode, acct_engine.preview_spot_order, req)
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/spot/order")
async def place_spot(req: SpotOrderRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)

    def _on_late_spot(late_res: Any) -> None:
        if isinstance(late_res, dict):
            ev_payload = None
            if late_res.get("event"):
                ev_payload = late_res
            elif isinstance(late_res.get("order"), dict):
                ord_d = late_res["order"]
                st = ord_d.get("status")
                if st == "filled":
                    ev_payload = {"event": "order_filled", "order": ord_d}
                elif st == "submitted":
                    ev_payload = {"event": "order_submitted", "order": ord_d}
                elif st == "unknown":
                    ev_payload = {"event": "order_unknown", "order": ord_d}
            if ev_payload is not None:
                enqueue_telegram_events(
                    [ev_payload], account_id=aid, account_label=_get_cached_account_label(aid)
                )
        ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.place_spot_order,
            req,
            False,
            None,
            idem_key,
            idempotency_key=idem_key,
            on_late_result=_on_late_spot,
            unknown_outcome_on_timeout=True,
        )
        if isinstance(res, dict) and res.get("event"):
            enqueue_telegram_events(
                [res],
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
        await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        if isinstance(res, dict) and res.get("unknown"):
            detail_msg = (
                res.get("message")
                or (res.get("order") or {}).get("note")
                or "手動委託回應狀態不明，已鎖定待對帳確認，請至歷史委託檢查"
            )
            if "不明" not in detail_msg:
                detail_msg = f"手動委託回應狀態不明：{detail_msg}"
            if "execution_summary" in res:
                return JSONResponse(status_code=400, content={**res, "detail": detail_msg},
                                    headers={"X-Order-Outcome": "unknown"})
            raise HTTPException(
                status_code=400,
                detail=detail_msg,
                headers={"X-Order-Outcome": "unknown"},
            )
        if "detail" in res and "execution_summary" in res:
            return JSONResponse(status_code=400, content=res)
        blocked = res.get("execution_summary", {}).get("blocked_shares", 0) > 0
        if (blocked or not res.get("queued")) and not res.get("sent_quantity") and not res.get("order"):
            return _blocked_spot_response(res)
        return res
    except spot_receipt.OrderConflict as exc:
        return JSONResponse(status_code=409, content={"detail": str(exc), "code": "split_plan_changed"})
    except HTTPException as exc:
        if exc.status_code not in (409, 504):
            raise
        saved = spot_receipt.saved_receipt(acct_db, idem_key, req.quantity)
        if not saved or "execution_summary" not in saved:
            raise
        return JSONResponse(status_code=exc.status_code, content={**saved, "detail": exc.detail, "unknown": True},
                            headers={**(exc.headers or {}), "X-Order-Outcome": "unknown"})
    except ValueError as exc:
        code = getattr(exc, "block_code", "")
        if code in ("broker_unhealthy", "recovery_pending"):
            blocked = [dict(quantity=req.quantity, block_code=code, reason=str(exc))]
            receipt = spot_receipt.summarize(None, [], req.quantity, blocked, replay=True)
            receipt.pop("idempotent_replay")
            receipt.pop("message")
            return _blocked_spot_response(receipt)
        raise HTTPException(status_code=400, detail=str(exc)) from exc


def _blocked_spot_response(res):
    first = (res.get("blocked") or [{}])[0]
    msg = res.get("message") or first.get("reason") or "手動委託遭風控閘門攔截，未能送出（請檢查系統與券商連線狀態）"
    status = 503 if first.get("block_code") in ("broker_unhealthy", "recovery_pending") else 400
    if "execution_summary" not in res:
        raise HTTPException(status_code=status, detail=msg)
    body = dict(res)
    if body["execution_summary"]["blocked_shares"] and not body.get("submitted") and not body.get("unknown"):
        body["definitely_unsent"] = True
    if "compensation" in body:
        msg += "。本日委託未送出，次一交易日預約已保存，請勿重複預約。"
    return JSONResponse(status_code=status, content={**body, "detail": msg})


@app.get("/api/custom-etfs/themes")
async def get_custom_etf_themes(request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    return await _run_account_http_read(
        acct_db.active_mode,
        acct_engine.get_bipartisan_etf_themes,
        coalesce_key="etf_themes",
    )


@app.get("/api/custom-etfs/themes/{theme_id}/kbars")
async def get_custom_etf_theme_kbars(
    theme_id: str,
    request: Request,
    days: int = Query(default=120, ge=15, le=KBAR_MAX_DAYS),
    range_key: Optional[str] = Query(default=None, alias="range"),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    rk = _validate_kbar_range(range_key)
    res = await _run_account_http_read(
        acct_db.active_mode,
        lambda: acct_engine.get_bipartisan_theme_kbars(theme_id, days, range_key=rk),
        coalesce_key=f"theme_kbars:{theme_id}:{days}:{rk or ''}",
        timeout_sec=_kbar_read_timeout(days, rk),
    )
    if res is None:
        raise HTTPException(status_code=404, detail="找不到該主題 ETF 範本")
    return res


@app.get("/api/custom-etfs/{etf_id}/kbars")
async def get_custom_etf_kbars(
    etf_id: str,
    request: Request,
    days: int = Query(default=120, ge=15, le=KBAR_MAX_DAYS),
    range_key: Optional[str] = Query(default=None, alias="range"),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    rk = _validate_kbar_range(range_key)
    try:
        res = await _run_account_http_read(
            acct_db.active_mode,
            lambda: acct_engine.get_custom_etf_kbars(etf_id, days, range_key=rk),
            coalesce_key=f"etf_kbars:{etf_id}:{days}:{rk or ''}",
            timeout_sec=_kbar_read_timeout(days, rk),
        )
    except (CorruptRowError, ValueError) as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if res is None:
        raise HTTPException(status_code=404, detail="找不到該自組 ETF")
    return res


@app.get("/api/custom-etfs")
async def list_custom_etfs(request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    return await _run_account_http_read(
        acct_db.active_mode,
        acct_engine.list_custom_etfs,
        coalesce_key="custom_etfs",
    )


@app.post("/api/custom-etfs")
async def create_custom_etf(req: CreateCustomETFRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)

    def _on_late_etf(_etf: Any) -> None:
        ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    try:
        etf = await _run_account_http_mutation(
            aid,
            acct_engine.create_custom_etf,
            req,
            idem_key,
            idempotency_key=idem_key,
            on_late_result=_on_late_etf,
            unknown_outcome_on_timeout=True,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return etf


@app.patch("/api/custom-etfs/{etf_id}")
async def update_custom_etf(etf_id: str, req: UpdateCustomETFRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    try:
        etf = await _run_account_http_mutation(
            aid,
            acct_engine.update_custom_etf,
            etf_id,
            req,
            unknown_outcome_on_timeout=False,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if not etf:
        raise HTTPException(status_code=404, detail="找不到該自組 ETF")
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return etf


@app.delete("/api/custom-etfs/{etf_id}")
async def delete_custom_etf(
    etf_id: str,
    request: Request,
    transfer_shares_to_manual: bool = Query(default=False),
):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    try:
        ok = await _run_account_http_mutation(
            aid,
            acct_engine.delete_custom_etf,
            etf_id,
            transfer_shares_to_manual,
            unknown_outcome_on_timeout=False,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    if not ok:
        raise HTTPException(status_code=404, detail="找不到該自組 ETF")
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return {"deleted": True}


@app.post("/api/custom-etfs/{etf_id}/preview")
async def preview_custom_etf_trade(
    etf_id: str, req: TradeCustomETFRequest, request: Request
):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        return await _run_account_http_read(
            acct_db.active_mode, acct_engine.preview_custom_etf_trade, etf_id, req
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/custom-etfs/{etf_id}/trade")
async def trade_custom_etf(
    etf_id: str, req: TradeCustomETFRequest, request: Request
):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)

    def _on_late_etf_trade(late_res: Any) -> None:
        if isinstance(late_res, dict) and late_res.get("event") and not late_res.get("idempotent_replay"):
            enqueue_telegram_events(
                [late_res],
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
        ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.trade_custom_etf,
            etf_id,
            req,
            idem_key,
            idempotency_key=idem_key,
            on_late_result=_on_late_etf_trade,
            unknown_outcome_on_timeout=True,
        )
        if isinstance(res, dict) and res.get("event") and not res.get("idempotent_replay"):
            enqueue_telegram_events(
                [res],
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
        await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        if isinstance(res, dict) and res.get("unknown"):
            detail_msg = (
                res.get("message")
                or f"自組 ETF 籃子交易含狀態不明委託，請先至歷史委託{'與永豐大戶投 App ' if aid in LIVE_ACCOUNT_IDS else ''}核對，切勿重複送單"
            )
            if "不明" not in detail_msg:
                detail_msg = f"自組 ETF 委託狀態不明：{detail_msg}"
            return JSONResponse(status_code=400, content={**res, "detail": detail_msg},
                                headers={"X-Order-Outcome": "unknown"})
        return res
    except spot_receipt.OrderConflict as exc:
        raise HTTPException(status_code=409, detail=str(exc)) from exc
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/custom-etfs/{etf_id}/compensations/cancel")
async def cancel_custom_etf_compensations(etf_id: str, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        res = await _run_account_http(
            acct_db.active_mode, acct_engine.cancel_custom_etf_compensations, etf_id
        )
        await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
        return res
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


# ---------- Off-Hours Open Compensation Queue ----------


@app.get("/api/compensation")
async def list_compensation(request: Request, status: Optional[str] = None):
    acct_db, _, _ = _resolve_account(request)
    items = await _run_account_http_read(
        acct_db.active_mode,
        acct_db.list_compensation_orders,
        status,
        coalesce_key=f"comp:{status or 'all'}",
    )
    return [c.model_dump() for c in items]


@app.post("/api/compensation/{comp_id}/cancel")
async def cancel_compensation(comp_id: str, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        item = await _run_account_http(
            acct_db.active_mode, acct_engine.cancel_compensation_order, comp_id
        )
        await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
        return item.model_dump()
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/compensation/flush")
async def flush_compensation(request: Request, simulate_open: bool = Query(default=False)):
    """Flush queued orders (in Paper mode, simulate_open=true lets you test RTH open right now)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    is_paper = acct_engine.broker.broker_type in PAPER_ACCOUNT_IDS

    def _on_late_flush(late_results: Any) -> None:
        if isinstance(late_results, list) and late_results:
            enqueue_telegram_events(
                late_results,
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
            ws_manager.broadcast_threadsafe(
                {"type": "refresh", "account_id": aid, "events": late_results}
            )
        else:
            ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    results = await _run_account_http_mutation(
        aid,
        acct_engine.process_compensation_queue,
        bool(simulate_open and is_paper),
        on_late_result=_on_late_flush,
        unknown_outcome_on_timeout=True,
    )
    if results:
        enqueue_telegram_events(
            results,
            account_id=aid,
            account_label=_get_cached_account_label(aid),
        )
    await ws_manager.broadcast(
        {"type": "refresh", "account_id": aid, "events": results}
    )
    return {"processed": len(results), "results": results}


# ---------- Legacy Pending Signals Endpoints (Removed in Phase 13: Direct Auto-Execution) ----------


@app.get("/api/signals")
async def list_signals(request: Request, status: Optional[str] = None):
    _resolve_account(request)
    return []


@app.post("/api/signals/{signal_id}/approve")
async def approve_signal(signal_id: str, request: Request):
    _resolve_account(request)
    raise HTTPException(
        status_code=410,
        detail="已移除半自動待放行訊號機制，所有機器人委託皆由系統自動送出",
    )


@app.post("/api/signals/{signal_id}/dismiss")
async def dismiss_signal(signal_id: str, request: Request):
    _resolve_account(request)
    raise HTTPException(
        status_code=410,
        detail="已移除半自動待放行訊號機制，所有機器人委託皆由系統自動送出",
    )


# ---------- Orders & Cashflow Ledger ----------


@app.get("/api/orders")
async def list_orders(request: Request):
    acct_db, _, _ = _resolve_account(request)
    return await _run_account_http_read(
        acct_db.active_mode, acct_db.order_history, coalesce_key="orders"
    )


@app.post("/api/orders/{order_id}/cancel")
async def cancel_order(order_id: str, request: Request):
    """P1-1: Request cancellation of any open order via broker API (runs on target account's own HTTP executor!)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        res = await _run_account_http(acct_db.active_mode, acct_engine.cancel_order_by_id, order_id)
        await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
        return res
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


class ResolveReviewRequest(StrictModel):
    action: Literal["mark_cancelled", "mark_filled"] = "mark_cancelled"
    fill_price: Optional[float] = Field(default=None, gt=0)
    filled_quantity: Optional[int] = Field(default=None, gt=0)
    fee_usd: Optional[float] = Field(default=None, ge=0)
    fee_only: bool = False
    expected_revision: Optional[dict[str, Any]] = None
    broker_order_id: Optional[str] = Field(default=None, max_length=64)
    note: str = Field(default="", max_length=200)
    idempotency_key: Optional[str] = Field(default=None, max_length=128)


@app.post("/api/orders/{order_id}/resolve-review")
async def resolve_review_order(order_id: str, req: ResolveReviewRequest, request: Request):
    """P0-3 / P0-5 / P0-9 / P1-6 / P1-8 / P1-2 (Round 5): Resolve an `unknown`, `needs_review`, or
    `cancel_pending` order (cancelled OR filled). Requires `X-Idempotency-Key` for `mark_filled`!
    """
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    if req.action == "mark_filled":
        idem_key: Optional[str] = _require_idempotency_key(request, req.idempotency_key)
    else:
        raw_idem = (request.headers.get("X-Idempotency-Key") or req.idempotency_key or "").strip()
        if raw_idem and not _IDEM_KEY_RE.match(raw_idem):
            raise HTTPException(
                status_code=400,
                detail="無效的 X-Idempotency-Key 格式（須為 8–128 碼英數字或 . _ : -）",
            )
        idem_key = raw_idem or None
    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.resolve_review_order,
            order_id,
            req.action,
            req.note,
            req.fill_price,
            req.filled_quantity,
            req.fee_usd,
            req.broker_order_id,
            idem_key,
            req.expected_revision,
            req.fee_only,
            idempotency_key=idem_key,
            unknown_outcome_on_timeout=(req.action == "mark_filled"),
        )
        await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        return res
    except ReviewConflict as exc:
        raise HTTPException(status_code=409, detail=str(exc)) from exc
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


class ReverseManualFillRequest(StrictModel):
    note: str = Field(default="", max_length=200)
    expected_revision: Optional[dict[str, Any]] = None
    idempotency_key: Optional[str] = Field(default=None, max_length=128)


@app.post("/api/orders/{order_id}/reverse")
@app.post("/api/orders/{order_id}/reverse-manual-fill")
async def reverse_manual_fill_order(order_id: str, req: ReverseManualFillRequest, request: Request):
    """P1-8: Atomically reverse a mistakenly entered manual fill resolution (`manually_filled=True`)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        key = (request.headers.get("X-Idempotency-Key") or req.idempotency_key or "").strip()
        if key and not _IDEM_KEY_RE.match(key):
            raise HTTPException(status_code=400, detail="無效的 X-Idempotency-Key 格式（須為 8–128 碼英數字或 . _ : -）")
        res = await _run_account_http_mutation(
            acct_db.active_mode, acct_engine.reverse_manual_fill, order_id, req.note, req.expected_revision,
            idempotency_key=key or None, unknown_outcome_on_timeout=False,
        )
        await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
        return res
    except ReviewConflict as exc:
        raise HTTPException(status_code=409, detail=str(exc)) from exc
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.get("/api/ledger")
async def list_ledger(request: Request):
    acct_db, _, _ = _resolve_account(request)
    entries = await _run_account_http_read(
        acct_db.active_mode, acct_db.list_ledger, coalesce_key="ledger"
    )
    return [c.model_dump() for c in entries]


@app.get("/api/ledger/export.csv")
async def export_ledger_csv(request: Request):
    acct_db, _, _ = _resolve_account(request)
    entries = await _run_account_http_read(
        acct_db.active_mode, acct_db.list_ledger, 1000, coalesce_key="ledger_csv"
    )
    buf = io.StringIO()
    writer = csv.writer(buf)
    ccy_col = account_currency(acct_db.active_mode)
    writer.writerow(
        [
            "時間 (UTC)",
            "機器人",
            "標的",
            "輪次",
            "停利階層",
            "賣出股數",
            "持倉均價",
            "賣出價",
            f"總成交額({ccy_col})",
            f"手續費與稅({ccy_col})",
            f"已實現淨利({ccy_col})",
            f"歸回網格本金({ccy_col})",
            f"抽離現金池利潤({ccy_col})",
            f"滾存複利({ccy_col})",
        ]
    )
    for e in entries:
        writer.writerow(
            [
                e.created_at,
                e.bot_name,
                e.symbol,
                e.cycle_count,
                e.tier_label,
                e.shares_sold,
                e.avg_cost,
                e.sell_price,
                e.gross_proceeds_usd,
                e.fee_usd,
                e.realized_profit_usd,
                e.principal_returned_usd,
                e.profit_skimmed_usd,
                e.profit_compounded_usd,
            ]
        )
    buf.seek(0)
    fname = f"grid_cashflow_ledger_{acct_db.active_mode}.csv"
    return StreamingResponse(
        iter(["\ufeff" + buf.getvalue()]),
        media_type="text/csv; charset=utf-8",
        headers={"Content-Disposition": f"attachment; filename={fname}"},
    )


# ---------- Pools, Settings, Kill Switch, Broker, Telegram ----------


@app.patch("/api/pools")
async def patch_pools(req: PoolPatchRequest, request: Request):
    """P1-13 / P1-17: Partial pool update with mandatory optimistic version locking when mutating cash."""
    acct_db, acct_engine, _ = _resolve_account(request)
    if (
        (req.broker_cash_usd is not None or req.skimmed_cash_pool_usd is not None)
        and req.expected_version is None
    ):
        raise HTTPException(
            status_code=400,
            detail="修改交割戶可用現金或抽水池時必須攜帶 expected_version 樂觀鎖版本號",
        )
    try:
        saved = await _run_account_http(acct_db.active_mode, acct_engine.patch_pools, req)
    except ValueError as exc:
        msg = str(exc)
        status = 409 if ("版本" in msg or "version" in msg.lower()) else 400
        raise HTTPException(status_code=status, detail=msg)
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return saved


@app.put("/api/pools")
async def update_pools(pools: PoolAllocation, request: Request):
    """P1-17: Enforce optimistic version locking on PUT /api/pools too so stale payloads get 409 Conflict!"""
    acct_db, acct_engine, _ = _resolve_account(request)

    def _save() -> dict[str, Any]:
        with acct_engine._mutation_lock("update_pools"):
            cb = False if pools.balance_confirmed is False else True
            return acct_db.save_pools(
                pools, expected_version=pools.version, confirm_balance=cb
            ).model_dump()

    try:
        saved = await _run_account_http_mutation(
            acct_db.active_mode, _save, unknown_outcome_on_timeout=False
        )
    except ValueError as exc:
        msg = str(exc)
        status = 409 if ("版本" in msg or "version" in msg.lower()) else 400
        raise HTTPException(status_code=status, detail=msg)
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return saved


class WithdrawSkimmedRequest(StrictModel):
    amount_usd: float = Field(gt=0)
    destination: Literal["external", "emergency"] = "external"
    idempotency_key: Optional[str] = Field(default=None, max_length=128)


@app.post("/api/pools/sync-broker-balance")
async def sync_broker_balance(request: Request):
    """Phase 12: Query live SinoPac bank balance and sync into local broker_cash_usd (with strict safety guards)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.sync_broker_balance_to_pools,
            unknown_outcome_on_timeout=False,
        )
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))
    _bump_account_mutation_version(aid)
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return res


@app.post("/api/pools/withdraw-skimmed")
async def withdraw_skimmed(req: WithdrawSkimmedRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    idem_key = _require_idempotency_key(request, req.idempotency_key)
    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.withdraw_skimmed_cash,
            req.amount_usd,
            req.destination,
            idem_key,
            idempotency_key=idem_key,
            unknown_outcome_on_timeout=True,
        )
        await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        return res
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


class KillSwitchRequest(StrictModel):
    enabled: bool


@app.post("/api/kill-switch")
async def set_kill_switch(req: KillSwitchRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode

    def _toggle() -> dict[str, Any]:
        # P0-1 / P1-2 / P2-2: Runs on strictly reserved `_kill_executor`.
        # When enabling: IMMEDIATELY latch in-memory emergency kill switch, then run DB persist (3 retries)
        # AND open-order cancellation IN PARALLEL so cancellation NEVER waits on a locked SQLite DB!
        if req.enabled:
            acct_engine.set_emergency_kill_latch(True)
            result: dict[str, Any] = {
                "ok": True,
                "account_id": aid,
                "kill_switch": True,
                "kill_switch_persisted": False,
                "kill_switch_in_memory_latched": True,
                "cancelled": 0,
                "cancel_pending": 0,
                "failed": 0,
            }

            def _append_err(msg: str) -> None:
                result["ok"] = False
                prev = result.get("error")
                result["error"] = f"{prev}；{msg}" if prev else msg

            def _do_persist() -> tuple[bool, Optional[str]]:
                last_err: Optional[str] = None
                for attempt in range(3):
                    ok_p, _, perr = acct_engine.ensure_kill_latch_persisted()
                    if ok_p:
                        return True, None
                    last_err = perr
                    if attempt < 2:
                        time.sleep(0.05 * (attempt + 1))
                return False, last_err

            pool = ThreadPoolExecutor(max_workers=2)
            try:
                fut_cancel = pool.submit(
                    acct_engine.emergency_cancel_all_open_orders,
                    "帳號急停啟動，自動撤銷此帳號所有在途掛單釋放圈存資金",
                )
                fut_persist = pool.submit(_do_persist)
                done, _ = cf_wait([fut_cancel, fut_persist], timeout=15.0)

                if fut_persist in done:
                    try:
                        ok_db, perr = fut_persist.result()
                    except Exception as exc:
                        ok_db, perr = False, str(exc)
                    if ok_db:
                        result["kill_switch_persisted"] = True
                    else:
                        result["failed"] = int(result["failed"]) + 1
                        _append_err(
                            f"寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）：{perr}"
                        )
                else:
                    result["failed"] = int(result["failed"]) + 1
                    _append_err(
                        "寫入資料庫急停旗標逾時（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）"
                    )

                if fut_cancel in done:
                    try:
                        summary = fut_cancel.result()
                    except Exception as exc:
                        result["failed"] = int(result["failed"]) + 1
                        _append_err(f"撤單異常：{exc}")
                        summary = None
                    if summary is not None:
                        result["cancelled"] = int(summary.get("cancelled", 0))
                        result["cancel_pending"] = int(summary.get("cancel_pending", 0))
                        cancel_failed = int(summary.get("failed", 0))
                        result["failed"] = int(result["failed"]) + cancel_failed
                        if cancel_failed > 0:
                            _append_err(
                                f"有 {cancel_failed} 筆在途委託撤單失敗，"
                                + ("請立即登入券商 App 手動確認" if aid in LIVE_ACCOUNT_IDS or aid == "ibkr" else "請至歷史委託手動確認")
                            )
                else:
                    result["failed"] = int(result["failed"]) + 1
                    _append_err("撤單等待逾時（急停已鎖定，背景仍持續撤單）")
            finally:
                pool.shutdown(wait=False)
            return result

        # Disabling kill switch: persist DB FIRST under `_kill_latch_lock`, release in-memory latch ONLY after DB succeeds!
        acct_engine.release_kill_switch_atomic()
        return {
            "ok": True,
            "account_id": aid,
            "kill_switch": False,
            "kill_switch_persisted": True,
            "kill_switch_in_memory_latched": False,
        }

    loop = asyncio.get_running_loop()
    try:
        res = await loop.run_in_executor(_get_kill_executor(), _toggle)
    except ValueError as exc:
        raise HTTPException(status_code=409, detail=str(exc))
    _bump_account_mutation_version(aid)
    # P2-1: NEVER call `acct_db.get_settings()` on the event loop (can freeze server 30s if acct_db is locked!)
    try:
        tg_settings = await _read_global_settings_offloop(timeout_sec=2.0)
    except Exception:
        tg_settings = _get_cached_global_settings_fast() or AppSettings()
    acct_label = _get_cached_account_label(aid)
    prefix = _account_badge_prefix(aid, acct_label)
    if req.enabled:
        err_suffix = f"\n⚠️ 警告：{esc(res['error'])}" if res.get("error") else ""
        enqueue_telegram_html(
            tg_settings,
            f"{prefix}<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 {res.get('cancelled', 0)} 筆、撤單確認中 {res.get('cancel_pending', 0)} 筆、失敗 {res.get('failed', 0)} 筆{err_suffix}",
        )
    else:
        enqueue_telegram_html(
            tg_settings,
            f"{prefix}<b>[✅ 帳號急停已解除]</b> 此帳號恢復監控與交易。",
        )
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    return res


class SettingsPatchRequest(StrictModel):
    broker_type: Optional[BrokerType] = None
    account_label: Optional[str] = Field(default=None, max_length=40)
    confirm_live_switch: bool = False
    color_scheme: Optional[Literal["tw", "us"]] = None
    fee_rate_pct: Optional[float] = Field(default=None, ge=0.0, le=5.0)
    monthly_fee_cap_usd: Optional[float] = Field(default=None, ge=0.0, le=10_000_000.0)
    overflow_fee_rate_pct: Optional[float] = Field(default=None, ge=0.0, le=10.0)
    overflow_min_fee_usd: Optional[float] = Field(default=None, ge=0.0, le=500.0)
    sec_fee_rate_per_million: Optional[float] = Field(default=None, ge=0.0, le=500.0)
    tw_fee_discount: Optional[float] = Field(default=None, ge=0.0, le=1.0)
    tw_odd_lot_min_fee_twd: Optional[float] = Field(default=None, ge=0.0, le=500.0)
    tw_common_lot_min_fee_twd: Optional[float] = Field(default=None, ge=0.0, le=500.0)
    tw_stock_tax_rate_pct: Optional[float] = Field(default=None, ge=0.0, le=5.0)
    tw_etf_tax_rate_pct: Optional[float] = Field(default=None, ge=0.0, le=5.0)
    default_currency: Optional[Literal["USD", "TWD"]] = None
    open_buffer_minutes: Optional[int] = Field(default=None, ge=0, le=30)
    max_buy_gap_chase_pct: Optional[float] = Field(default=None, ge=0.1, le=25.0)
    max_sell_gap_drop_pct: Optional[float] = Field(default=None, ge=0.1, le=25.0)
    protect_sell_avg_cost: Optional[bool] = None
    enforce_rth_in_paper: Optional[bool] = None
    proximity_stage_pct: Optional[float] = Field(default=None, ge=0.0, le=10.0)
    proximity_withdraw_pct: Optional[float] = Field(default=None, ge=0.2, le=25.0)
    approach_alert_pct: Optional[float] = Field(default=None, ge=0.2, le=25.0)
    # Wave 2 (A5): velocity brake removed — still accepted (ignored) so older clients never get a 422
    velocity_guard_enabled: Optional[bool] = None
    velocity_threshold_pct: Optional[float] = Field(default=None, ge=0.5, le=25.0)
    velocity_window_minutes: Optional[float] = Field(default=None, ge=0.5, le=60.0)
    velocity_reversal_pct: Optional[float] = Field(default=None, ge=0.1, le=10.0)
    velocity_cooldown_minutes: Optional[float] = Field(default=None, ge=0.5, le=60.0)
    reconcile_interval_minutes: Optional[int] = Field(default=None, ge=1, le=120)
    cash_reconcile_tolerance_usd: Optional[float] = Field(default=None, ge=0.0, le=100_000.0)
    auto_sync_broker_cash: Optional[bool] = None
    strict_live_balance_check: Optional[bool] = None
    block_buy_on_cash_mismatch: Optional[bool] = None
    protect_active_bot_reserve: Optional[bool] = None
    buy_cash_buffer_pct: Optional[float] = Field(default=None, ge=0.0, le=20.0)
    shioaji_api_key: Optional[str] = None
    shioaji_secret_key: Optional[str] = None
    shioaji_ca_path: Optional[str] = None
    shioaji_ca_password: Optional[str] = None
    shioaji_person_id: Optional[str] = None
    telegram_bot_token: Optional[str] = None
    telegram_chat_id: Optional[str] = None
    access_pin: Optional[str] = None


_SECRET_FIELDS = (
    "shioaji_api_key",
    "shioaji_secret_key",
    "shioaji_ca_path",
    "shioaji_ca_password",
    "shioaji_person_id",
    "telegram_bot_token",
)


@app.put("/api/settings")
async def update_settings(req: SettingsPatchRequest, request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    patch = req.model_dump(exclude_none=True, exclude={"confirm_live_switch"})

    # P2-12: Reject any secret value containing mask bullets ('•') instead of silently accepting/corrupting!
    for secret_field in _SECRET_FIELDS:
        if secret_field in patch:
            val = patch[secret_field]
            if "\u2022" in val:
                raise HTTPException(
                    status_code=400,
                    detail=f"敏感欄位 {secret_field} 不可包含遮罩字元 (•)，若不修改請留空略過或輸入完整新值",
                )

    # P0-6 & P2-3 & P2-8: Enforce minimum PIN length (>= 8 chars) and perform PBKDF2 hashing OUTSIDE lock!
    pin_hash_override: Optional[str] = None
    new_pin_raw: str = ""
    clear_pin = False
    if "access_pin" in patch:
        new_pin = (patch.pop("access_pin") or "").strip()
        if new_pin:
            if len(new_pin) < _MIN_PIN_LENGTH:
                raise HTTPException(
                    status_code=400,
                    detail=f"存取 PIN 碼長度至少需 {_MIN_PIN_LENGTH} 碼以上（建議英數混合以防暴力猜解）",
                )
            new_pin_raw = new_pin
            pin_hash_override = await _run_auth(_hash_pin, new_pin)
        else:
            clear_pin = True
        _pin_verify_cache.clear()

    # P1-7: In multi-account mode, NEVER allow PUT /api/settings to switch broker_type (must use /api/accounts/switch!)
    if not _is_monkeypatched_single_engine() and "broker_type" in patch:
        req_broker = patch.pop("broker_type")
        if req_broker != acct_db.active_mode:
            raise HTTPException(
                status_code=400,
                detail="多帳號模式不可透過 /api/settings 切換券商帳號，請改用 /api/accounts/switch",
            )

    # P0-6 & P0-7 & P2-5: Invalidate global settings cache version BEFORE saving PIN/Telegram so older
    # in-flight monitor reads can NEVER overwrite a newer PIN cache entry!
    if pin_hash_override or clear_pin or "telegram_bot_token" in patch or "telegram_chat_id" in patch:
        _invalidate_global_settings_cache_version()
    aid = acct_db.active_mode
    try:
        res = await _run_account_http_mutation(
            aid,
            acct_engine.apply_settings_atomic,
            patch,
            bool(req.confirm_live_switch),
            pin_hash_override,
            clear_pin,
            unknown_outcome_on_timeout=False,
        )
    except (ValueError, ValidationError, SecretsDecryptError, RuntimeError) as exc:
        raise HTTPException(status_code=400, detail=str(exc))

    if "account_label" in patch:
        _cache_account_label(aid, str(patch["account_label"]))

    # P1-5 / P2-1 / P2-5 / P2-8: Track verified PIN length OFF event loop + bump versioned settings cache!
    def _post_settings_pin() -> Optional[str]:
        gdb = _global_db()
        if pin_hash_override and new_pin_raw:
            gdb.set_config_kv("access_pin_len", str(len(new_pin_raw)))
            _seed_pin_cache(pin_hash_override, new_pin_raw)
            s_fresh = _bump_global_settings_cache(gdb.get_settings())
            return _issue_device_session(s_fresh)
        if clear_pin:
            gdb.set_config_kv("access_pin_len", "0")
            _bump_global_settings_cache(gdb.get_settings())
            return ""
        if "telegram_bot_token" in patch or "telegram_chat_id" in patch:
            _bump_global_settings_cache(gdb.get_settings())
        return None

    tok_res = await _run_auth(_post_settings_pin, timeout_sec=5.0)
    if tok_res is not None and isinstance(res, dict):
        res["session_token"] = tok_res

    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    # Phase 12 R2 P3-5: Also trigger post-connect order sync -> reconciliation when settings saved new
    # broker credentials and connected, so bank cash appears immediately without waiting 5 minutes!
    if (
        isinstance(res, dict)
        and res.get("broker_changed")
        and isinstance(res.get("broker"), dict)
        and res["broker"].get("connected")
        and aid not in PAPER_ACCOUNT_IDS
    ):
        _schedule_post_connect_sync(aid, acct_engine)
    return res


@app.post("/api/paper/reset")
async def reset_paper_sandbox(request: Request):
    """P0-8: Wipe demo/test bots, positions, signals, orders & reset Paper pools (403 outside Paper mode)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        res = await _run_account_http(acct_db.active_mode, acct_engine.reset_paper_sandbox)
    except ValueError as exc:
        raise HTTPException(status_code=403, detail=str(exc))
    await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
    return res


_post_connect_tasks: set[asyncio.Task[Any]] = set()


def _schedule_post_connect_sync(aid: BrokerType, acct_engine: StrategyEngine) -> None:
    """Phase 12 (P3-5 / P3-6 / P3-9): Shared post-connect background task for BOTH `/api/broker/reconnect`
    and `PUT /api/settings` (when broker credentials change and connect).
    Runs `sync_broker_orders(periodic=False)` BEFORE `reconcile_positions()` with `on_late_result`
    so fills arriving past the 25s HTTP cap (or when `reconcile_positions()` raises) NEVER drop Telegram alerts!
    """

    def _do_post_connect_sync() -> list[dict[str, Any]]:
        check_mutation_cancelled("post_connect_sync")
        evs = acct_engine.sync_broker_orders(periodic=False)
        try:
            acct_engine.reconcile_positions()
        except Exception:
            logger.warning(
                "Post-connect reconcile_positions failed for %s (preserving %d synced events)",
                aid,
                len(evs),
                exc_info=True,
            )
        return evs

    def _on_late_post_connect(late_res: Any) -> None:
        late_evs = late_res if isinstance(late_res, list) else []
        _bump_account_mutation_version(aid)
        if late_evs:
            enqueue_telegram_events(
                late_evs,
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
            ws_manager.broadcast_threadsafe(
                {"type": "refresh", "account_id": aid, "events": late_evs}
            )
        else:
            ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    async def _runner() -> None:
        try:
            evs = await _run_account_http_mutation(
                aid,
                _do_post_connect_sync,
                on_late_result=_on_late_post_connect,
                unknown_outcome_on_timeout=False,
            )
            _bump_account_mutation_version(aid)
            if evs:
                enqueue_telegram_events(
                    evs,
                    account_id=aid,
                    account_label=_get_cached_account_label(aid),
                )
                await ws_manager.broadcast({"type": "refresh", "account_id": aid, "events": evs})
            else:
                await ws_manager.broadcast({"type": "refresh", "account_id": aid})
        except HTTPException as exc:
            logger.warning(
                "Post-connect background sync/reconcile for %s returned HTTP %s: %s",
                aid,
                exc.status_code,
                exc.detail,
            )
        except Exception:
            logger.warning("Post-connect background sync/reconcile failed for %s", aid, exc_info=True)

    bg_task = asyncio.create_task(_runner())
    _post_connect_tasks.add(bg_task)
    bg_task.add_done_callback(_post_connect_tasks.discard)


@app.post("/api/broker/reconnect")
async def reconnect_broker(request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    status = await _run_account_http(aid, acct_engine.reload_broker)
    _bump_account_mutation_version(aid)
    await ws_manager.broadcast({"type": "refresh", "account_id": aid})
    if isinstance(status, dict) and status.get("connected") and aid not in PAPER_ACCOUNT_IDS:
        _schedule_post_connect_sync(aid, acct_engine)
    return status


@app.post("/api/broker/sync")
async def sync_broker_status(request: Request):
    """Manually trigger broker open-order sync + full holdings & USD cash balance reconciliation."""
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode

    def _do_sync():
        check_mutation_cancelled("sync_broker_status")
        return acct_engine.sync_broker_orders(), acct_engine.reconcile_positions()

    def _on_late_sync(late_res: Any) -> None:
        late_evs = (
            late_res[0]
            if (isinstance(late_res, tuple) and len(late_res) >= 1 and isinstance(late_res[0], list))
            else []
        )
        if late_evs:
            enqueue_telegram_events(
                late_evs,
                account_id=aid,
                account_label=_get_cached_account_label(aid),
            )
            ws_manager.broadcast_threadsafe(
                {"type": "refresh", "account_id": aid, "events": late_evs}
            )
        else:
            ws_manager.broadcast_threadsafe({"type": "refresh", "account_id": aid})

    synced_events, recon = await _run_account_http_mutation(
        aid,
        _do_sync,
        on_late_result=_on_late_sync,
        unknown_outcome_on_timeout=False,
    )
    if synced_events:
        enqueue_telegram_events(
            synced_events,
            account_id=aid,
            account_label=_get_cached_account_label(aid),
        )
    await ws_manager.broadcast(
        {"type": "refresh", "account_id": aid, "events": synced_events}
    )
    return {"synced_events": synced_events, "reconciliation": recon}


@app.post("/api/broker/apply-cash-sync")
async def apply_broker_cash_sync(request: Request):
    """Align local broker_cash_usd to broker API's reported USD balance (keeps E.SUN emergency & skimmed pool intact)."""
    acct_db, acct_engine, _ = _resolve_account(request)
    try:
        res = await _run_account_http(acct_db.active_mode, acct_engine.apply_broker_cash_sync)
        _bump_account_mutation_version(acct_db.active_mode)
        await ws_manager.broadcast({"type": "refresh", "account_id": acct_db.active_mode})
        return res
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc))


@app.post("/api/telegram/test")
async def test_telegram(request: Request):
    acct_db, acct_engine, _ = _resolve_account(request)
    aid = acct_db.active_mode
    settings = await _run_account_http(aid, acct_db.get_settings)
    lbl = _cache_account_label(aid, acct_engine.get_account_display_label(settings))
    prefix = _account_badge_prefix(aid, lbl)
    ok, msg = await send_telegram_message(
        settings,
        f"{prefix}<b>[GridTrader 測試通知]</b> 你的 GridTrader 寬網格機器人 Telegram 推播已成功連線！",
    )
    if not ok:
        raise HTTPException(status_code=400, detail=msg)
    return {"ok": True, "message": msg}


# ---------- WebSocket ----------


@app.websocket("/ws")
async def websocket_endpoint(ws: WebSocket):
    # P2-5: Enforce the SAME Host + Origin + Sec-Fetch-Site allowlist on WebSocket handshake
    # (even when PIN is disabled, preventing cross-site WebSocket hijacking / DNS rebinding!).
    host = (ws.headers.get("host") or "").strip().lower()
    if host and not _is_allowed_host(host):
        await ws.close(code=4403)
        return
    origin = (ws.headers.get("origin") or "").strip()
    is_capacitor = origin.lower() == "capacitor://localhost"
    sec_fetch_site = (ws.headers.get("sec-fetch-site") or "").strip().lower()
    if sec_fetch_site == "cross-site" and not is_capacitor:
        await ws.close(code=4403)
        return
    if origin:
        same_host = bool(host and origin.lower() in (f"http://{host}", f"https://{host}"))
        if not same_host and not _ALLOWED_ORIGIN_RE.match(origin):
            await ws.close(code=4403)
            return

    try:
        settings = await _read_global_settings_offloop(timeout_sec=5.0)
    except Exception:
        await ws.close(code=1013)
        return
    if _has_pin_enabled(settings):
        # P1-14: ONLY accept short-lived single-use WS ticket (NEVER ?pin= in URL query!)
        ticket = (ws.query_params.get("ticket") or "").strip()
        if not _consume_ws_ticket(ticket):
            await ws.close(code=4401)
            return
    await ws_manager.connect(ws)
    try:
        while True:
            txt = await ws.receive_text()
            if txt.strip() == "ping":
                await ws.send_json({"type": "pong"})
    except WebSocketDisconnect:
        ws_manager.disconnect(ws)
    except Exception:
        ws_manager.disconnect(ws)


# ---------- Static PWA Serving (Production Single-Process Mode) ----------

if FRONTEND_DIST.exists():
    assets_dir = FRONTEND_DIST / "assets"
    if assets_dir.exists():
        app.mount("/assets", StaticFiles(directory=str(assets_dir)), name="assets")

    _FRONTEND_ROOT = FRONTEND_DIST.resolve()

    @app.get("/{full_path:path}")
    async def serve_spa(full_path: str):
        # P0-1: Never serve SPA HTML for unknown /api/* routes and strictly block path traversal!
        if full_path == "api" or full_path.startswith("api/"):
            raise HTTPException(status_code=404, detail="API endpoint not found")
        if (
            full_path
            and "\x00" not in full_path
            and "\\" not in full_path
            and not full_path.startswith("/")
            and not Path(full_path).is_absolute()
        ):
            try:
                candidate = (_FRONTEND_ROOT / full_path).resolve()
                if candidate.is_relative_to(_FRONTEND_ROOT) and candidate.is_file():
                    return FileResponse(str(candidate))
            except Exception:
                pass
        return FileResponse(str(_FRONTEND_ROOT / "index.html"))
