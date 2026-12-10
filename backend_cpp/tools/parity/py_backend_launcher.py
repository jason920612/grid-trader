#!/usr/bin/env python3
"""Boot the Python reference backend (backend/main.py) fully OFFLINE in an isolated data directory.

Harness-only helper for api_diff.py (GridTrader M4-C2 dual-engine HTTP parity).  Nothing under backend/ is
modified: every adjustment below is a runtime monkeypatch applied in THIS process before the app is imported.

    backend/.venv/Scripts/python.exe -I -B py_backend_launcher.py --port N --data-dir DIR [--no-monitor]

* GRIDTRADER_DB_PATH=<DIR>/grid_trader.db  -> every ledger, the global config DB, the encrypted secrets store,
  its key file and the long-range K-bar cache live in DIR (backend/main.py derives all of them from that path).
* brokers.paper.MarketDataProvider.__init__ is wrapped so `enable_live_yahoo=False` always (deterministic
  offline catalog quotes / synthetic K-bars; the TWSE calendar sync thread is never started).
* Outbound network is refused for every non-loopback host at three layers: socket (getaddrinfo / connect /
  create_connection), httpx (Client.send / AsyncClient.send, which also covers httpx.get & co.), requests
  (Session.request) and urllib (urlopen).  No Yahoo / TWSE / TPEx / FinMind / Stooq / Telegram / Shioaji traffic.
* --no-monitor mirrors `gridtrader_cpp --no-monitor`: the 7 per-account background monitor loops and their
  watchdog are not started (they would evaluate bots / flush queues on a 10 s timer -> timing-dependent output).
  The Telegram worker still starts (it never sends: no token is configured in a fresh data dir).
* uvicorn serves 127.0.0.1:N (log_level warning, no access log).  Readiness = GET /api/health -> 200.
"""
from __future__ import annotations

import argparse
import inspect
import ipaddress
import os
import socket
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
_SCRUB_PREFIXES = ("GRIDTRADER_", "SHIOAJI", "TELEGRAM")
_PROXY_VARS = {"http_proxy", "https_proxy", "all_proxy", "no_proxy", "ftp_proxy", "ws_proxy", "wss_proxy"}


class NetworkBlocked(OSError):
    """Raised for any attempt to reach a non-loopback host from the reference server."""


def _is_loopback_host(host: object) -> bool:
    if host is None:
        return True  # passive bind / getaddrinfo(None, port)
    if isinstance(host, bytes):
        host = host.decode("ascii", "replace")
    h = str(host).strip().strip("[]").lower()
    if h in ("", "localhost"):
        return True
    try:
        return ipaddress.ip_address(h.split("%", 1)[0]).is_loopback
    except ValueError:
        return False


def _addr_host(address: object) -> object:
    if isinstance(address, (tuple, list)) and address:
        return address[0]
    return address  # AF_UNIX path or other family: let it through only if loopback-like


def install_network_guard() -> None:
    """Refuse every non-loopback connection attempt (DNS included) for the lifetime of this process."""
    orig_getaddrinfo = socket.getaddrinfo
    orig_create_connection = socket.create_connection
    orig_connect = socket.socket.connect
    orig_connect_ex = socket.socket.connect_ex

    def guarded_getaddrinfo(host, *args, **kwargs):
        if not _is_loopback_host(host):
            raise socket.gaierror(socket.EAI_NONAME, f"parity harness: network blocked ({host})")
        return orig_getaddrinfo(host, *args, **kwargs)

    def guarded_create_connection(address, *args, **kwargs):
        if not _is_loopback_host(_addr_host(address)):
            raise NetworkBlocked(f"parity harness: network blocked ({address!r})")
        return orig_create_connection(address, *args, **kwargs)

    def guarded_connect(self, address):
        if self.family in (socket.AF_INET, socket.AF_INET6) and not _is_loopback_host(_addr_host(address)):
            raise NetworkBlocked(f"parity harness: network blocked ({address!r})")
        return orig_connect(self, address)

    def guarded_connect_ex(self, address):
        if self.family in (socket.AF_INET, socket.AF_INET6) and not _is_loopback_host(_addr_host(address)):
            raise NetworkBlocked(f"parity harness: network blocked ({address!r})")
        return orig_connect_ex(self, address)

    socket.getaddrinfo = guarded_getaddrinfo
    socket.create_connection = guarded_create_connection
    socket.socket.connect = guarded_connect
    socket.socket.connect_ex = guarded_connect_ex

    try:
        import httpx

        orig_send = httpx.Client.send
        orig_async_send = httpx.AsyncClient.send

        def guarded_send(self, request, *args, **kwargs):
            if not _is_loopback_host(request.url.host):
                raise httpx.ConnectError(f"parity harness: network blocked ({request.url.host})", request=request)
            return orig_send(self, request, *args, **kwargs)

        async def guarded_async_send(self, request, *args, **kwargs):
            if not _is_loopback_host(request.url.host):
                raise httpx.ConnectError(f"parity harness: network blocked ({request.url.host})", request=request)
            return await orig_async_send(self, request, *args, **kwargs)

        httpx.Client.send = guarded_send
        httpx.AsyncClient.send = guarded_async_send
    except ImportError:
        pass

    try:
        import requests
        from urllib.parse import urlsplit

        orig_request = requests.Session.request

        def guarded_request(self, method, url, *args, **kwargs):
            if not _is_loopback_host(urlsplit(str(url)).hostname):
                raise requests.exceptions.ConnectionError(f"parity harness: network blocked ({url})")
            return orig_request(self, method, url, *args, **kwargs)

        requests.Session.request = guarded_request
    except ImportError:
        pass

    import urllib.error
    import urllib.request
    from urllib.parse import urlsplit as _urlsplit

    orig_urlopen = urllib.request.urlopen

    def guarded_urlopen(url, *args, **kwargs):
        full = url.full_url if isinstance(url, urllib.request.Request) else str(url)
        if not _is_loopback_host(_urlsplit(full).hostname):
            raise urllib.error.URLError(f"parity harness: network blocked ({full})")
        return orig_urlopen(url, *args, **kwargs)

    urllib.request.urlopen = guarded_urlopen


def force_offline_market_data() -> None:
    from backend.brokers import paper

    cls = paper.MarketDataProvider
    orig_init = cls.__init__
    sig = inspect.signature(orig_init)

    def offline_init(self, *args, **kwargs):
        bound = sig.bind(self, *args, **kwargs)
        bound.arguments["enable_live_yahoo"] = False
        orig_init(*bound.args, **bound.kwargs)

    offline_init.__wrapped__ = orig_init  # type: ignore[attr-defined]
    cls.__init__ = offline_init  # type: ignore[method-assign]


def disable_monitors(gt_main) -> None:
    def no_monitor(acct_id, force_replace=False):  # noqa: ARG001 - same signature as the original
        return None

    async def no_watchdog() -> None:
        return None

    gt_main._spawn_supervised_monitor = no_monitor
    gt_main._monitor_watchdog_loop = no_watchdog


def scrub_environment(db_path: str) -> None:
    for key in list(os.environ):
        up = key.upper()
        if up.startswith(_SCRUB_PREFIXES) or key.lower() in _PROXY_VARS:
            del os.environ[key]
    os.environ["GRIDTRADER_DB_PATH"] = db_path
    os.environ["NO_PROXY"] = "*"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--data-dir", required=True)
    ap.add_argument("--no-monitor", action="store_true", help="do not start the background monitor loops")
    args = ap.parse_args()

    if not (1024 <= args.port <= 65535) or args.port == 8000:
        print(f"py_backend_launcher: refusing port {args.port}", file=sys.stderr)
        return 2
    data_dir = os.path.realpath(os.path.abspath(args.data_dir))
    real_data = os.path.realpath(os.path.join(REPO, "data"))
    if not os.path.isdir(data_dir):
        print(f"py_backend_launcher: data dir does not exist: {data_dir}", file=sys.stderr)
        return 2
    if os.path.normcase(data_dir) == os.path.normcase(real_data) or os.path.normcase(data_dir).startswith(
        os.path.normcase(real_data) + os.sep
    ):
        print("py_backend_launcher: refusing to run against the real data directory", file=sys.stderr)
        return 2
    if os.listdir(data_dir):
        print(f"py_backend_launcher: data dir must be empty (fresh isolated run): {data_dir}", file=sys.stderr)
        return 2

    scrub_environment(os.path.join(data_dir, "grid_trader.db"))
    sys.dont_write_bytecode = True  # never write __pycache__ into backend/
    os.chdir(data_dir)  # stray relative-path writes (e.g. shioaji.log) land in the temp dir, never the repo
    if REPO not in sys.path:
        sys.path.insert(0, REPO)  # backend/main.py uses package-relative imports -> import as `backend.main`

    install_network_guard()
    force_offline_market_data()
    import backend.main as gt_main  # noqa: E402 - must follow the patches above

    if args.no_monitor:
        disable_monitors(gt_main)

    import uvicorn

    config = uvicorn.Config(
        gt_main.app,
        host="127.0.0.1",
        port=args.port,
        log_level="warning",
        access_log=False,
        lifespan="on",
    )
    uvicorn.Server(config).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
