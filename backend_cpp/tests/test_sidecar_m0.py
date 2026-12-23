#!/usr/bin/env python3
"""M0 integration tests for broker_sidecar/{sidecar,fake_sidecar}.py (stdlib unittest, no broker, no secrets).

Every test spawns the sidecar exactly like the C++ backend will:  python -I -B <script> --tier ... , writes the
one-time token to stdin, reads the ready line, connects (Unix socket on POSIX, 127.0.0.1 TCP everywhere) and
speaks NDJSON JSON-RPC 2.0.  Any JSON float on the wire fails the test (Decimal-as-string contract).

Run:  python -I -B backend_cpp/tests/test_sidecar_m0.py

Besides the subprocess protocol tests, ToWireTest / SdkErrorTest / ShioajiBrokerUnitTest import sidecar.py
in-process and drive the production ShioajiBroker against a scripted fake SDK (Decimal / Enum / DealsView /
Contract / Trade objects shaped like Shioaji 1.8's) - no network, no credentials.
"""
import ast
import datetime
import decimal
import enum
import hashlib
import json
import os
import queue
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
from unittest.mock import patch

HERE = os.path.dirname(os.path.abspath(__file__))
SIDECAR_DIR = os.path.normpath(os.path.join(HERE, "..", "..", "broker_sidecar"))
REAL = os.path.join(SIDECAR_DIR, "sidecar.py")
FAKE = os.path.join(SIDECAR_DIR, "fake_sidecar.py")
if SIDECAR_DIR not in sys.path:
    sys.path.insert(0, SIDECAR_DIR)  # -I drops the script dir; import the production module in-process
import sidecar as sc_mod  # noqa: E402

STDLIB_ALLOWED = {"socket", "json", "threading", "queue", "sys", "os", "hashlib", "gc", "time", "signal"}
FORBIDDEN = {"asyncio", "logging", "decimal", "sqlite3", "pydantic", "fastapi", "pandas", "numpy", "uvicorn",
             "starlette", "requests", "httpx", "aiohttp"}
REQUIRED_METHODS = {
    "sys.hello", "sys.ping", "sys.shutdown", "session.open", "session.close", "session.usage", "session.ca_expiry",
    "contract.fetch", "contract.get", "contract.info", "quote.subscribe", "quote.unsubscribe", "quote.snapshots",
    "order.place", "order.cancel", "order.sync", "account.positions", "account.balance", "account.settlements",
    "stock.reserve",
}
REQUIRED_EVENTS = {"evt.tick", "evt.bidask", "evt.order", "evt.trades", "evt.session", "evt.halt", "evt.log"}
HAS_UDS = os.name == "posix" and hasattr(socket, "AF_UNIX")


def imported_modules(path):
    """(top-level module roots, all module roots) imported by a Python file, from its AST."""
    with open(path, "r", encoding="utf-8") as fh:
        tree = ast.parse(fh.read(), filename=path)
    top, every = set(), set()
    for node in ast.walk(tree):
        names = []
        if isinstance(node, ast.Import):
            names = [a.name.split(".")[0] for a in node.names]
        elif isinstance(node, ast.ImportFrom):
            names = [(node.module or "").split(".")[0]] if node.level == 0 else ["<relative>"]
        every.update(names)
        if names and node in tree.body:
            top.update(names)
    return top, every


def no_float(text):
    raise AssertionError("JSON float on the wire: %s (decimals must be strings)" % text)


class RpcFailure(Exception):
    def __init__(self, error):
        Exception.__init__(self, "%s %s" % (error.get("code"), error.get("message")))
        self.error = error
        self.code = error.get("code")


class Sidecar:
    """Spawn + drive one sidecar process."""

    def __init__(self, script, tier="sim", transport=None, extra=(), token=None, send_token=True):
        self.transport = transport or ("unix" if HAS_UDS else "tcp")
        self.tmpdir = tempfile.mkdtemp(prefix="gtsc_")
        args = [sys.executable, "-I", "-B", script, "--tier", tier]
        if self.transport == "unix":
            self.uds = os.path.join(self.tmpdir, "sidecar.sock")
            args += ["--unix-socket", self.uds]
        else:
            args += ["--tcp-host", "127.0.0.1", "--tcp-port", "0"]
        args += list(extra)
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.stderr_lines = []
        self._stdout_q = queue.Queue()
        threading.Thread(target=self._pump, args=(self.proc.stdout, self._stdout_q), daemon=True).start()
        threading.Thread(target=self._drain_stderr, daemon=True).start()
        self.token = token or os.urandom(24).hex()
        if send_token:
            self.proc.stdin.write((self.token + "\n").encode("ascii"))
            self.proc.stdin.flush()
        self.sock = None
        self.buf = b""
        self.events = []
        self.next_id = 0
        self.ready = None

    @staticmethod
    def _pump(stream, q):
        for line in iter(stream.readline, b""):
            q.put(line)
        q.put(None)

    def _drain_stderr(self):
        for line in iter(self.proc.stderr.readline, b""):
            self.stderr_lines.append(line.decode("utf-8", "replace").rstrip())

    def wait_ready(self, timeout=15.0):
        line = self._stdout_q.get(timeout=timeout)
        if line is None:
            raise AssertionError("sidecar exited before ready (rc=%s): %s" % (self.proc.wait(5), self.stderr_lines))
        self.ready = json.loads(line.decode("utf-8"))
        assert self.ready["event"] == "ready", self.ready
        return self.ready

    def connect(self):
        if self.ready is None:
            self.wait_ready()
        if self.ready["transport"] == "unix":
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(self.ready["path"])
        else:
            s = socket.create_connection((self.ready["host"], self.ready["port"]), timeout=10)
        self.sock = s
        self.buf = b""
        return s

    def send_raw(self, data):
        self.sock.sendall(data)

    def send(self, method, params=None, rid=None):
        if rid is None:
            self.next_id += 1
            rid = self.next_id
        msg = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        self.sock.sendall((json.dumps(msg) + "\n").encode("utf-8"))
        return rid

    def recv(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buf:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("no message within %.1fs" % timeout)
            self.sock.settimeout(remaining)
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                raise TimeoutError("no message within %.1fs" % timeout)
            if not chunk:
                raise ConnectionError("sidecar closed the connection")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("ascii"), parse_float=no_float)

    def reply(self, timeout=5.0):
        """Next response (has an "id" key, possibly null); server-push events are stashed."""
        deadline = time.monotonic() + timeout
        while True:
            msg = self.recv(max(deadline - time.monotonic(), 0.001))
            if "id" in msg:
                return msg
            self.events.append(msg)

    def response(self, rid, timeout=5.0):
        deadline = time.monotonic() + timeout
        while True:
            msg = self.recv(max(deadline - time.monotonic(), 0.001))
            if "id" not in msg:
                assert msg.get("jsonrpc") == "2.0" and msg.get("method", "").startswith("evt."), msg
                self.events.append(msg)
                continue
            if msg["id"] == rid:
                return msg

    def call(self, method, params=None, timeout=5.0):
        msg = self.response(self.send(method, params), timeout)
        if "error" in msg:
            raise RpcFailure(msg["error"])
        return msg["result"]

    def hello(self):
        return self.call("sys.hello", {"token": self.token, "client": "test_sidecar_m0", "protocol_version": "1.1"})

    def wait_event(self, predicate, timeout=5.0):
        for i, ev in enumerate(self.events):
            if predicate(ev):
                return self.events.pop(i)
        deadline = time.monotonic() + timeout
        while True:
            msg = self.recv(max(deadline - time.monotonic(), 0.001))
            if "id" in msg:
                continue
            if predicate(msg):
                return msg
            self.events.append(msg)

    def close_stdin(self):
        self.proc.stdin.close()

    def wait_exit(self, timeout=15.0):
        return self.proc.wait(timeout)

    def cleanup(self):
        try:
            if self.sock is not None:
                self.sock.close()
        except OSError:
            pass
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(5)
        for f in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            try:
                f.close()
            except (OSError, ValueError):
                pass


def open_session(sc, api_key="FAKE-KEY-0001", simulation=True, **extra):
    params = {"api_key": api_key, "secret_key": "FAKE-SECRET", "simulation": simulation}
    params.update(extra)
    return sc.call("session.open", params)


REQUIRED_ORDER_FIELDS = ("price_type", "time_in_force", "order_lot", "order_cond")


def order_params(sid, code="2330", action="Buy", price="2255", quantity=1, **overrides):
    """A complete, valid order.place parameter set (every required field explicit)."""
    params = {"session_id": sid, "code": code, "action": action, "price": price, "quantity": quantity,
              "price_type": "LMT", "time_in_force": "ROD", "order_lot": "Common", "order_cond": "Cash"}
    params.update(overrides)
    return params


def assert_no_floats(testcase, value, path="$"):
    if isinstance(value, float):
        testcase.fail("float on the wire at %s: %r" % (path, value))
    if isinstance(value, dict):
        for k, v in value.items():
            assert_no_floats(testcase, v, "%s.%s" % (path, k))
    elif isinstance(value, list):
        for i, v in enumerate(value):
            assert_no_floats(testcase, v, "%s[%d]" % (path, i))


class SidecarTestCase(unittest.TestCase):
    def spawn(self, script=FAKE, **kw):
        sc = Sidecar(script, **kw)
        self.addCleanup(sc.cleanup)
        return sc

    def connected(self, script=FAKE, **kw):
        sc = self.spawn(script, **kw)
        sc.connect()
        hello = sc.hello()
        return sc, hello


# =============================================================================================== static purity
class StaticPurityTest(unittest.TestCase):
    def check_file(self, path, extra_allowed):
        top, every = imported_modules(path)
        self.assertFalse(every & FORBIDDEN, "%s imports forbidden modules: %s" % (path, sorted(every & FORBIDDEN)))
        unexpected = every - STDLIB_ALLOWED - extra_allowed
        self.assertFalse(unexpected, "%s imports modules outside the allow-list: %s" % (path, sorted(unexpected)))
        return top, every

    def test_sidecar_imports_only_allowed_stdlib(self):
        top, every = self.check_file(REAL, {"shioaji"})
        self.assertIn("shioaji", every, "sidecar.py must wrap the Shioaji SDK")
        self.assertNotIn("shioaji", top, "shioaji must be imported lazily (not at module top level)")

    def test_fake_imports_only_allowed_stdlib(self):
        # subprocess: fake.inject spawn_child only (os.spawnv deadlocks on Windows: the CRT locks the stdin fd the
        # watcher thread is blocked reading).  The production sidecar.py stays on the strict allow-list.
        _, every = self.check_file(FAKE, {"sidecar", "subprocess"})
        self.assertNotIn("shioaji", every, "the fake must never touch the real SDK")

    def test_checker_detects_violations(self):  # negative control for the purity checker itself
        with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False, encoding="utf-8") as fh:
            fh.write("import json\nfrom asyncio import sleep\ndef f():\n    import decimal\n")
            bad = fh.name
        try:
            _, every = imported_modules(bad)
            self.assertEqual(every & FORBIDDEN, {"asyncio", "decimal"})
        finally:
            os.unlink(bad)

    def test_python_sources_compile(self):
        for path in (REAL, FAKE):
            with open(path, "r", encoding="utf-8") as fh:
                compile(fh.read(), path, "exec")


# ================================================================================================ handshake
class HandshakeTest(SidecarTestCase):
    def test_hello_and_ping(self):
        sc, hello = self.connected()
        self.assertEqual(hello["protocol_version"], "1.1")
        self.assertEqual(hello["tier"], "sim")
        self.assertEqual(hello["pid"], sc.ready["pid"])  # the ready line and sys.hello come from one process
        if os.name == "posix":
            self.assertEqual(hello["pid"], sc.proc.pid)
        # Windows: sys.executable may be a venv/py launcher that spawns the real interpreter as a child, so the
        # Popen pid is the launcher's - the sidecar's own pid is the one it announced on its ready line.
        self.assertTrue(REQUIRED_METHODS <= set(hello["methods"]), REQUIRED_METHODS - set(hello["methods"]))
        self.assertEqual(set(hello["events"]), REQUIRED_EVENTS)
        pong = sc.call("sys.ping", {"nonce": "n-42"})
        self.assertTrue(pong["pong"])
        self.assertEqual(pong["nonce"], "n-42")
        self.assertIsInstance(pong["server_time_ns"], int)
        self.assertIn("events_dropped", pong["stats"])

    def test_wrong_token_rejected_then_correct_token_accepted(self):
        sc = self.spawn()
        sc.connect()
        rid = sc.send("sys.hello", {"token": "0" * 48})
        msg = sc.response(rid)
        self.assertEqual(msg["error"]["code"], -32001)
        with self.assertRaises(ConnectionError):
            sc.recv(3.0)  # server closed the unauthenticated connection
        sc.connect()
        self.assertEqual(sc.hello()["tier"], "sim")

    def test_first_request_must_be_hello(self):
        sc = self.spawn()
        sc.connect()
        msg = sc.response(sc.send("sys.ping", {}))
        self.assertEqual(msg["error"]["code"], -32002)

    def test_token_is_single_use(self):
        sc, _ = self.connected()
        # The listener is closed after the first successful hello: a second client cannot even connect.
        if sc.ready["transport"] == "unix":
            self.assertFalse(os.path.exists(sc.ready["path"]) and self._can_connect_unix(sc.ready["path"]))
        else:
            with self.assertRaises(OSError):
                socket.create_connection((sc.ready["host"], sc.ready["port"]), timeout=2).close()

    @staticmethod
    def _can_connect_unix(path):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            s.connect(path)
            return True
        except OSError:
            return False
        finally:
            s.close()

    @unittest.skipUnless(HAS_UDS, "Unix domain sockets are POSIX-only")
    def test_unix_socket_mode_0600(self):
        sc = self.spawn(transport="unix")
        sc.wait_ready()
        mode = stat.S_IMODE(os.stat(sc.ready["path"]).st_mode)
        self.assertEqual(mode, 0o600, oct(mode))
        sc.connect()
        sc.hello()

    def test_tcp_loopback_random_port(self):
        sc = self.spawn(transport="tcp")
        ready = sc.wait_ready()
        self.assertEqual(ready["host"], "127.0.0.1")
        self.assertGreater(ready["port"], 0)
        sc.connect()
        self.assertEqual(sc.hello()["transport"], "tcp")

    def test_cli_rejects_non_loopback_host(self):
        proc = subprocess.run([sys.executable, "-I", "-B", FAKE, "--tier", "sim", "--tcp-host", "0.0.0.0",
                               "--tcp-port", "0"], input=b"", capture_output=True, timeout=30)
        self.assertEqual(proc.returncode, 2, proc.stderr)

    def test_missing_token_exits_3(self):
        sc = self.spawn(send_token=False)
        sc.close_stdin()
        self.assertEqual(sc.wait_exit(), 3)


# ============================================================================================ protocol errors
class ProtocolErrorTest(SidecarTestCase):
    def test_error_codes(self):
        sc, _ = self.connected()
        sc.send_raw(b"{not json\n")
        self.assertEqual(sc.reply()["error"]["code"], -32700)
        sc.send_raw(b'[{"jsonrpc":"2.0","id":1,"method":"sys.ping"}]\n')
        self.assertEqual(sc.reply()["error"]["code"], -32600)
        sc.send_raw(b'{"jsonrpc":"2.0","method":"sys.ping"}\n')  # no id
        self.assertEqual(sc.reply()["error"]["code"], -32600)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("no.such_method", {})
        self.assertEqual(ctx.exception.code, -32601)
        rid = sc.next_id = sc.next_id + 1
        sc.send_raw(('{"jsonrpc":"2.0","id":%d,"method":"order.sync","params":[1,2]}\n' % rid).encode())
        self.assertEqual(sc.response(rid)["error"]["code"], -32602)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("order.sync", {"session_id": "deadbeef"})
        self.assertEqual(ctx.exception.code, -32011)

    def test_float_price_is_rejected(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        for bad in (612.5, "612,5", "-1", "1e3", "", "abc", "0"):
            with self.assertRaises(RpcFailure) as ctx:
                sc.call("order.place", order_params(sid, price=bad))
            self.assertEqual(ctx.exception.code, -32602, bad)
            self.assertIn("'price'", ctx.exception.error["message"], bad)  # rejected for the price itself
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("order.place", order_params(sid, action="Hold"))
        self.assertEqual(ctx.exception.code, -32602)
        self.assertIn("'action'", ctx.exception.error["message"])

    def test_order_place_requires_every_execution_field(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        for field in REQUIRED_ORDER_FIELDS:
            params = order_params(sid)
            del params[field]
            with self.assertRaises(RpcFailure) as ctx:
                sc.call("order.place", params)
            self.assertEqual(ctx.exception.code, -32602, field)
            self.assertIn("'%s'" % field, ctx.exception.error["message"], field)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("order.place", order_params(sid, price_type="MKP", price="0"))
        self.assertEqual(ctx.exception.code, -32602)
        self.assertIn("MKP", ctx.exception.error["message"])
        # Nothing above reached the exchange
        self.assertEqual(sc.call("fake.state")["sessions"][sid]["orders"], {})
        mkt = sc.call("order.place", order_params(sid, price_type="MKT", time_in_force="IOC", price="0"))
        self.assertEqual(mkt["trade"]["order"]["price_type"], "MKT")
        odd = sc.call("order.place", order_params(sid, order_lot="IntradayOdd", quantity=50))
        self.assertEqual((odd["trade"]["order"]["order_lot"], odd["order_quantity"]), ("IntradayOdd", 50))

    def test_invalid_mutation_params_are_definitely_not_sent(self):
        """P1-2: a refusal raised before the SDK is reported with outcome_unknown:false / retryable:false."""
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        for params in (order_params(sid, price="abc"), order_params(sid, quantity=500),
                       order_params("f" * 64), order_params(sid, code="9999")):
            with self.assertRaises(RpcFailure) as ctx:
                sc.call("order.place", params)
            data = ctx.exception.error.get("data") or {}
            self.assertIs(data.get("outcome_unknown"), False, ctx.exception.error)
            self.assertIs(data.get("retryable"), False, ctx.exception.error)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("order.cancel", {"session_id": sid, "order_id": "nope"})
        self.assertEqual(ctx.exception.code, -32021)
        self.assertIs(ctx.exception.error["data"]["outcome_unknown"], False)
        rid = sc.next_id = sc.next_id + 1
        sc.send_raw(('{"jsonrpc":"2.0","id":%d,"method":"order.place","params":[1]}\n' % rid).encode())
        err = sc.response(rid)["error"]
        self.assertEqual((err["code"], err["data"]["outcome_unknown"]), (-32602, False))
        with self.assertRaises(RpcFailure) as ctx:  # read-only methods carry no mutation data
            sc.call("contract.get", {"session_id": sid, "code": "9999"})
        self.assertNotIn("data", ctx.exception.error)
        self.assertEqual(sc.call("fake.state")["sessions"][sid]["orders"], {})

    def test_quantity_caps_lots_and_odd_shares(self):
        """P1-5: Common/Fixing <= 499 lots, Odd/IntradayOdd <= 999 shares; above -> INVALID_PARAMS, never sent."""
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        for lot, bad in (("Common", 500), ("Fixing", 500), ("Common", 999999), ("Odd", 1000), ("IntradayOdd", 1000),
                         ("IntradayOdd", 999999)):
            with self.assertRaises(RpcFailure) as ctx:
                sc.call("order.place", order_params(sid, order_lot=lot, quantity=bad))
            self.assertEqual(ctx.exception.code, -32602, (lot, bad))
            self.assertIn("'quantity'", ctx.exception.error["message"], (lot, bad))
        self.assertEqual(sc.call("fake.state")["sessions"][sid]["orders"], {})  # nothing reached the exchange
        sc.call("fake.configure", {"order_mode": "no_fill"})
        for lot, ok in (("Common", 499), ("Fixing", 1), ("Odd", 999), ("IntradayOdd", 999), ("IntradayOdd", 1)):
            res = sc.call("order.place", order_params(sid, order_lot=lot, quantity=ok))
            self.assertEqual((res["trade"]["order"]["order_lot"], res["order_quantity"]), (lot, ok))


# ================================================================================================ fake broker
class FakeBrokerTest(SidecarTestCase):
    def test_tier_firewall(self):
        sc, _ = self.connected()
        with self.assertRaises(RpcFailure) as ctx:
            open_session(sc, simulation=False)
        self.assertEqual(ctx.exception.code, -32010)
        live, hello = self.connected(tier="live")
        self.assertEqual(hello["tier"], "live")
        with self.assertRaises(RpcFailure) as ctx:
            open_session(live, simulation=True)
        self.assertEqual(ctx.exception.code, -32010)
        with self.assertRaises(RpcFailure) as ctx:
            open_session(live, simulation=False)  # live requires CA activation params
        self.assertEqual(ctx.exception.code, -32602)
        res = open_session(live, simulation=False, ca_path="/nonexistent/fake.pfx", ca_passwd="x")
        self.assertFalse(res["simulation"])

    def test_session_lifecycle_and_queries(self):
        sc, _ = self.connected()
        res = open_session(sc, api_key="FAKE-KEY-XYZ")
        expected_sid = hashlib.sha256(b"FAKE-KEY-XYZ|1").hexdigest()
        self.assertEqual(res["session_id"], expected_sid)
        self.assertFalse(res["reused"])
        self.assertEqual(sc.wait_event(lambda e: e["method"] == "evt.session")["params"]["kind"], "opened")
        self.assertTrue(open_session(sc, api_key="FAKE-KEY-XYZ")["reused"])
        sid = res["session_id"]
        c = sc.call("contract.get", {"session_id": sid, "code": "2330"})["contract"]
        self.assertEqual((c["code"], c["exchange"], c["reference"]), ("2330", "TSE", "2260"))
        info = sc.call("contract.info", {"session_id": sid, "code": "2330"})["stock_info"]
        self.assertIn("disposition_level", info)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("contract.get", {"session_id": sid, "code": "9999"})
        self.assertEqual(ctx.exception.code, -32020)
        snaps = sc.call("quote.snapshots", {"session_id": sid, "codes": ["2330", "0050"]})["snapshots"]
        self.assertEqual([s["code"] for s in snaps], ["2330", "0050"])
        self.assertIsInstance(snaps[0]["close"], str)
        self.assertLess(abs(snaps[0]["ts"] - time.time_ns()), 60 * 10 ** 9)  # P1-4: true UTC ns, not +8 h
        self.assertEqual(sc.call("account.positions", {"session_id": sid})["positions"][0]["price"], "2210.5")
        self.assertEqual(sc.call("account.balance", {"session_id": sid})["balance"]["acc_balance"], "1000000")
        self.assertEqual(len(sc.call("account.settlements", {"session_id": sid})["settlements"]), 3)
        self.assertIn("remaining_bytes", sc.call("session.usage", {"session_id": sid}))
        self.assertTrue(sc.call("session.ca_expiry", {"session_id": sid})["expires_at"].startswith("2027"))
        self.assertTrue(sc.call("stock.reserve", {"session_id": sid, "code": "2330", "share": 1000})
                        ["response"]["response"]["status"])
        self.assertTrue(sc.call("session.close", {"session_id": sid})["ok"])
        with self.assertRaises(RpcFailure):
            sc.call("session.usage", {"session_id": sid})

    def test_m3_forced_relogin_null_settlements_and_line_cap(self):
        """M3 P1-3 force / expect_login_id CAS, P1-5 null settlements, P1-2 announced cap + oversize reply."""
        sc, hello = self.connected()
        self.assertEqual(hello["max_line_bytes"], 16 << 20)
        first = open_session(sc, api_key="FAKE-KEY-RL")
        sid = first["session_id"]
        self.assertEqual((first["reused"], first["relogin"]), (False, False))
        again = open_session(sc, api_key="FAKE-KEY-RL")
        self.assertEqual((again["reused"], again["login_id"]), (True, first["login_id"]))
        forced = open_session(sc, api_key="FAKE-KEY-RL", force=True, expect_login_id=first["login_id"])
        self.assertEqual((forced["reused"], forced["relogin"]), (False, True))
        self.assertGreater(forced["login_id"], first["login_id"])
        ev = sc.wait_event(lambda e: e["method"] == "evt.session" and e["params"]["kind"] == "relogin")
        self.assertEqual(ev["params"]["login_id"], forced["login_id"])
        late = open_session(sc, api_key="FAKE-KEY-RL", force=True, expect_login_id=first["login_id"])
        self.assertEqual((late["reused"], late["login_id"]), (True, forced["login_id"]))  # CAS lost: reuse
        self.assertEqual(sc.call("fake.state", {})["logins"][sid], 2)
        sc.call("fake.configure", {"settlements_none": True})
        self.assertIsNone(sc.call("account.settlements", {"session_id": sid})["settlements"])
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("fake.inject", {"fault": "big_reply", "bytes": (16 << 20) + 1}, timeout=60.0)
        self.assertEqual(ctx.exception.code, -32603)
        self.assertEqual(ctx.exception.error["data"]["max_line_bytes"], 16 << 20)
        self.assertTrue(sc.call("sys.ping", {"nonce": 1})["pong"])  # the connection survived

    def test_tick_and_bidask_push(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"tick_interval_ms": 5})
        sc.call("quote.subscribe", {"session_id": sid, "code": "2330", "quote_type": "tick"})
        ticks = [sc.wait_event(lambda e: e["method"] == "evt.tick") for _ in range(10)]
        seqs = [t["params"]["tick"]["seq"] for t in ticks]
        self.assertEqual(seqs, sorted(seqs))
        for t in ticks:
            p = t["params"]
            self.assertEqual((p["session_id"], p["code"]), (sid, "2330"))
            self.assertIsInstance(p["tick"]["close"], str)
            self.assertIsInstance(p["tick"]["volume"], int)
            self.assertIsInstance(p["recv_ns"], int)
            self.assertIs(p["simtrade"], False)  # P1-3: required top-level boolean
            self.assertTrue(p["tick"]["datetime"].endswith("+08:00"), p["tick"]["datetime"])  # explicit offset
        self.assertTrue(sc.call("quote.unsubscribe", {"session_id": sid, "code": "2330"})["was_subscribed"])
        sc.call("quote.subscribe", {"session_id": sid, "code": "2317", "quote_type": "bidask"})
        ev = sc.wait_event(lambda e: e["method"] == "evt.bidask")["params"]
        ba = ev["bidask"]
        self.assertEqual(len(ba["bid_price"]), 5)
        self.assertTrue(all(isinstance(x, str) for x in ba["bid_price"] + ba["ask_price"]))
        self.assertIs(ev["simtrade"], False)
        self.assertTrue(ba["datetime"].endswith("+08:00"))
        sc.call("fake.inject", {"fault": "push_tick", "session_id": sid, "code": "0050", "close": "199.85"})
        pushed = sc.wait_event(lambda e: e["method"] == "evt.tick" and e["params"]["code"] == "0050")
        self.assertEqual(pushed["params"]["tick"]["close"], "199.85")
        sc.call("fake.inject", {"fault": "push_tick", "session_id": sid, "code": "6488", "close": "350",
                                "simtrade": True})
        trial = sc.wait_event(lambda e: e["method"] == "evt.tick" and e["params"]["code"] == "6488")
        self.assertIs(trial["params"]["simtrade"], True)

    def _place(self, sc, sid, qty=1, price="2255"):
        return sc.call("order.place", order_params(sid, price=price, quantity=qty, custom_field="GT01"))

    def test_r29_fake_callbacks_cannot_rewrite_an_earlier_ack_or_sync(self):
        from fake_sidecar import FakeBroker

        sc = types.SimpleNamespace(options={}, is_kill_active=lambda kind: False, emit=lambda *args: None)
        fake = FakeBroker(sc)
        sid = "sim"
        fake.sessions[sid] = {"orders": {}}
        fake.config.update(order_mode="partial_stay", partial_fills=[3])
        # Force both callbacks before the RPC can serialize its PendingSubmit reply.
        fake._later = lambda delay, callback, *args: callback(*args)
        ack = fake.order_place(order_params(sid, quantity=10))
        poll = fake.order_sync({"session_id": sid})["trades"][0]
        done = fake.order_cancel({"session_id": sid, "order_id": ack["order_id"]})
        for row, state, dealt, cancelled in ((ack, "PendingSubmit", 0, 0), (poll, "PartFilled", 3, 0),
                                              (done, "Cancelled", 3, 7)):
            status = row["trade"]["status"]
            for source in (row, status):
                self.assertEqual((source["status"], source["deal_quantity"], source["cancel_quantity"]),
                                 (state, dealt, cancelled))
            self.assertEqual(sum(d["quantity"] for d in status["deals"]), dealt)

    def test_order_full_fill(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        trade = self._place(sc, sid, qty=2)
        self.assertEqual(trade["status"], "PendingSubmit")
        self.assertEqual(trade["trade"]["order"]["price"], "2255")
        oid = trade["order_id"]
        ev = sc.wait_event(lambda e: e["method"] == "evt.order" and e["params"]["event"]["order"]["id"] == oid)
        self.assertEqual(ev["params"]["state_name"], "StockOrder")
        self.assertEqual(ev["params"]["event"]["status"]["status"], "Submitted")
        deal = sc.wait_event(lambda e: e["method"] == "evt.trades")["params"]
        self.assertEqual((deal["state"], deal["event"]["quantity"], deal["event"]["price"]), ("SDEAL", 2, "2255"))
        self.assertEqual(deal["event"]["status_after"], "Filled")
        synced = sc.call("order.sync", {"session_id": sid})["trades"]
        self.assertEqual([t["status"] for t in synced if t["order_id"] == oid], ["Filled"])

    def test_order_partial_fill(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"order_mode": "partial", "partial_fills": [1, 2]})
        oid = self._place(sc, sid, qty=3)["order_id"]
        d1 = sc.wait_event(lambda e: e["method"] == "evt.trades")["params"]["event"]
        d2 = sc.wait_event(lambda e: e["method"] == "evt.trades")["params"]["event"]
        self.assertEqual([(d1["quantity"], d1["status_after"]), (d2["quantity"], d2["status_after"])],
                         [(1, "PartFilled"), (2, "Filled")])
        self.assertEqual(sc.call("fake.state")["sessions"][sid]["orders"][oid], "Filled")

    def test_partial_then_cancel_remainder(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"order_mode": "partial_stay", "partial_fills": [1, 2]})
        oid = self._place(sc, sid, qty=3)["order_id"]
        self.assertEqual(sc.wait_event(lambda e: e["method"] == "evt.trades")["params"]["event"]["status_after"],
                         "PartFilled")
        res = sc.call("order.cancel", {"session_id": sid, "order_id": oid})
        self.assertEqual((res["status"], res["deal_quantity"], res["cancel_quantity"]), ("Cancelled", 1, 2))
        ev = sc.wait_event(lambda e: e["method"] == "evt.order" and
                           e["params"]["event"]["operation"]["op_type"] == "Cancel")
        self.assertEqual(ev["params"]["event"]["status"]["status"], "Cancelled")

    def test_reject_and_inactive(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"order_mode": "reject", "reject_msg": "price out of band"})
        rej = self._place(sc, sid)
        self.assertEqual((rej["status"], rej["msg"]), ("Failed", "price out of band"))
        ev = sc.wait_event(lambda e: e["method"] == "evt.order")["params"]["event"]["operation"]
        self.assertEqual((ev["op_code"], ev["op_msg"]), ("88", "price out of band"))
        sc.call("fake.configure", {"order_mode": "inactive"})
        self.assertEqual(self._place(sc, sid)["status"], "Inactive")

    def test_cancel_unknown_order(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("order.cancel", {"session_id": sid, "order_id": "nope"})
        self.assertEqual(ctx.exception.code, -32021)

    def test_sdk_error_passthrough(self):
        """M1 P1-1 + red-team P1-2: a failed order.place is NEVER retryable and its outcome is UNKNOWN by default;
        only the proven not-sent classes (SystemMaintenance / CaExpiredError / AccountNotSignError) report false."""
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        expected = (  # mode, code, exc_type, outcome_unknown, MRO name that must be present
            ("sdk_timeout", -32005, "ShioajiTimeoutError", True, "TimeoutError"),
            ("sdk_disconnect", -32000, "ShioajiConnectionError", True, "ConnectionError"),
            ("sdk_outcome_unknown", -32000, "OrderOutcomeUnknownError", True, "ShioajiError"),
            ("sdk_error", -32000, "ShioajiError", True, "Exception"),  # generic: unknown by default
            ("sdk_maintenance", -32000, "SystemMaintenance", False, "ShioajiError"),
            ("sdk_ca_expired", -32000, "CaExpiredError", False, "CaError"),
            ("sdk_not_signed", -32000, "AccountNotSignError", False, "ShioajiError"),
            ("sdk_validation_error", -32000, "ValidationError", True, "ValueError"),  # M2 P1-3: pydantic -> unknown
        )
        for mode, code, exc_type, unknown, mro_name in expected:
            sc.call("fake.configure", {"order_mode": mode})
            with self.assertRaises(RpcFailure) as ctx:
                self._place(sc, sid)
            data = ctx.exception.error["data"]
            self.assertEqual((ctx.exception.code, data["exc_type"]), (code, exc_type), mode)
            self.assertIs(data["retryable"], False, mode)
            self.assertIs(data["outcome_unknown"], unknown, mode)
            self.assertEqual(data["exc_mro"][0], exc_type, mode)
            self.assertIn(mro_name, data["exc_mro"], mode)

    def test_cancel_faults_are_outcome_unknown(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"order_mode": "no_fill"})
        oid = self._place(sc, sid)["order_id"]
        for mode, code, unknown in (("sdk_timeout", -32005, True), ("sdk_disconnect", -32000, True),
                                    ("sdk_error", -32000, True), ("sdk_maintenance", -32000, False)):
            sc.call("fake.configure", {"cancel_mode": mode})
            with self.assertRaises(RpcFailure) as ctx:
                sc.call("order.cancel", {"session_id": sid, "order_id": oid})
            data = ctx.exception.error["data"]
            self.assertEqual(ctx.exception.code, code, mode)
            self.assertIs(data["retryable"], False, mode)
            self.assertIs(data["outcome_unknown"], unknown, mode)
        sc.call("fake.configure", {"cancel_mode": "ok"})
        self.assertEqual(sc.call("order.cancel", {"session_id": sid, "order_id": oid})["status"], "Cancelled")

    def test_timeout_does_not_block_other_lanes(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.configure", {"order_mode": "timeout"})
        rid = sc.send("order.place", order_params(sid, action="Sell", price="2300"))
        t0 = time.monotonic()
        self.assertTrue(sc.call("sys.ping", {"nonce": 1})["pong"])  # inline lane answers immediately
        self.assertEqual(sc.call("contract.get", {"session_id": sid, "code": "2317"})["contract"]["code"], "2317")
        self.assertLess(time.monotonic() - t0, 2.0)
        with self.assertRaises(TimeoutError):
            sc.response(rid, timeout=0.5)  # the hung order call never answers -> client-side timeout

    def test_stall_injection(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        self.assertEqual(sc.call("fake.inject", {"fault": "stall", "count": 1})["count"], 1)
        stalled = sc.send("account.balance", {"session_id": sid})
        with self.assertRaises(TimeoutError):
            sc.response(stalled, timeout=0.5)
        self.assertEqual(sc.call("account.balance", {"session_id": sid})["balance"]["acc_balance"], "1000000")

    def test_session_events_injection(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("fake.inject", {"fault": "session_down", "session_id": sid})
        self.assertEqual(sc.wait_event(lambda e: e["method"] == "evt.session" and
                                       e["params"]["kind"] == "session_down")["params"]["session_id"], sid)
        sc.call("fake.inject", {"fault": "sdk_event", "session_id": sid})
        ev = sc.wait_event(lambda e: e["method"] == "evt.session" and e["params"]["kind"] == "sdk_event")
        self.assertEqual(ev["params"]["event_code"], 13)


# ================================================================================================= lifecycle
class LifecycleTest(SidecarTestCase):
    def test_stdin_eof_logs_out_and_exits_cleanly(self):
        sc, _ = self.connected()
        sid = open_session(sc)["session_id"]
        sc.call("quote.subscribe", {"session_id": sid, "code": "2330"})
        sc.close_stdin()
        kinds = []
        try:
            while True:
                msg = sc.recv(10.0)
                if msg.get("method") == "evt.session":
                    kinds.append(msg["params"]["kind"])
        except ConnectionError:
            pass
        self.assertEqual(sc.wait_exit(), 0, sc.stderr_lines)
        self.assertIn("closed", kinds)  # session logged out before exit
        self.assertIn("sidecar_exit", kinds)

    def test_sys_shutdown(self):
        sc, _ = self.connected()
        self.assertTrue(sc.call("sys.shutdown")["ok"])
        self.assertEqual(sc.wait_exit(), 0)

    def test_disconnect_injection_terminates_sidecar(self):
        sc, _ = self.connected()
        open_session(sc)
        sc.call("fake.inject", {"fault": "disconnect"})
        with self.assertRaises(ConnectionError):
            while True:
                sc.recv(10.0)
        self.assertEqual(sc.wait_exit(), 0)

    def test_client_disconnect_terminates_sidecar(self):
        sc, _ = self.connected()
        sc.sock.close()
        sc.sock = None
        self.assertEqual(sc.wait_exit(), 0)

    @unittest.skipUnless(HAS_UDS, "Unix domain sockets are POSIX-only")
    def test_unix_socket_removed_on_exit(self):
        sc, _ = self.connected(transport="unix")
        path = sc.ready["path"]
        sc.close_stdin()
        self.assertEqual(sc.wait_exit(), 0)
        self.assertFalse(os.path.exists(path))


# ======================================================================================== real sidecar.py
class RealSidecarTest(SidecarTestCase):
    """The production sidecar without the SDK touching the network (no credentials are ever used)."""

    def test_hello_ping_and_lazy_sdk(self):
        sc, hello = self.connected(REAL)
        self.assertEqual(hello["sdk"]["name"], "shioaji")
        self.assertFalse(hello["sdk"]["loaded"], "shioaji must not be imported before session.open")
        self.assertTrue(REQUIRED_METHODS <= set(hello["methods"]))
        self.assertFalse(any(m.startswith("fake.") for m in hello["methods"]))
        self.assertEqual(sc.call("sys.ping", {"nonce": 7})["nonce"], 7)

    def test_errors_without_session(self):
        sc, _ = self.connected(REAL)
        for method, params in (("order.place", order_params("x" * 64, price="1")),
                               ("quote.subscribe", {"session_id": "x" * 64, "code": "2330"}),
                               ("account.balance", {"session_id": "x" * 64})):
            with self.assertRaises(RpcFailure) as ctx:
                sc.call(method, params)
            self.assertEqual(ctx.exception.code, -32011, method)
        with self.assertRaises(RpcFailure) as ctx:
            sc.call("fake.configure", {})
        self.assertEqual(ctx.exception.code, -32601)

    def test_tier_firewall_before_any_sdk_call(self):
        sc, _ = self.connected(REAL)
        with self.assertRaises(RpcFailure) as ctx:
            open_session(sc, simulation=False)
        self.assertEqual(ctx.exception.code, -32010)
        self.assertFalse(sc.call("sys.hello")["sdk"]["loaded"])
        live, _ = self.connected(REAL, tier="live")
        with self.assertRaises(RpcFailure) as ctx:
            open_session(live, simulation=False)  # no CA -> rejected before login
        self.assertEqual(ctx.exception.code, -32602)

    def test_stdin_eof_exit(self):
        sc, _ = self.connected(REAL)
        sc.close_stdin()
        self.assertEqual(sc.wait_exit(), 0, sc.stderr_lines)


# ===================================================================== in-process: fake Shioaji 1.8 SDK objects
D = decimal.Decimal


class FakeAction(enum.Enum):
    Buy = "Buy"
    Sell = "Sell"


class FakeStatus(enum.Enum):
    PendingSubmit = "PendingSubmit"
    PreSubmitted = "PreSubmitted"
    Submitted = "Submitted"
    PartFilled = "PartFilled"
    Cancelled = "Cancelled"


class FakeExchange(enum.Enum):
    TSE = "TSE"


class FakeDeal:
    """Native-style object: __slots__ only, no __dict__, no dict()/keys()."""
    __slots__ = ("seq", "price", "quantity", "ts")

    def __init__(self, seq, price, quantity, ts):
        self.seq, self.price, self.quantity, self.ts = seq, price, quantity, ts


class DealsView:
    """Shioaji-style read-only view: __iter__ + __len__ + __getitem__, nothing else (no __dict__)."""
    __slots__ = ("_deals",)

    def __init__(self, deals):
        self._deals = list(deals)

    def __iter__(self):
        return iter(self._deals)

    def __len__(self):
        return len(self._deals)

    def __getitem__(self, i):
        return self._deals[i]


class FakeContract:
    def __init__(self, code="2330"):
        self.code, self.name, self.exchange = code, "TSMC", FakeExchange.TSE
        self.reference, self.limit_up, self.limit_down = D("2260.00"), D("2485"), D("2035.0")
        self.update_date = "2026/12/04"
        self._private = "never on the wire"


class FakeOrderObj:
    def __init__(self, **kw):
        self.__dict__.update(kw)


def fake_trade(order_id="ab12", deals=()):
    order = FakeOrderObj(id=order_id, seqno="000123", ordno="X0001", action=FakeAction.Buy, price=D("2255.50"),
                         quantity=3, price_type="LMT", order_lot="Common")
    status = FakeOrderObj(id=order_id, status=FakeStatus.PartFilled, status_code="00", msg="",
                          order_quantity=3, deal_quantity=1, cancel_quantity=0, modified_price=D("0E-8"),
                          order_datetime=datetime.datetime(2026, 12, 4, 9, 1, 2), deals=DealsView(deals))
    return FakeOrderObj(contract=FakeContract(), order=order, status=status)


class FakeApi:
    def __init__(self):
        self.stock_account = FakeOrderObj(account_type="S", person_id="A123456789", account_id="0000001", broker_id="9A95")
        self.Contracts = FakeOrderObj(Stocks={"2330": FakeContract()})
        self.place_calls, self.cancel_calls, self.update_calls = [], [], 0
        self.place_exc = self.cancel_exc = self.update_exc = None
        self.trades = [fake_trade(deals=[FakeDeal("d1", D("2255.5"), 1, 1733272862000000000)])]
        self.trades[0].order.account = self.stock_account

    def place_order(self, contract, order, timeout=None):
        self.place_calls.append((contract, order, timeout))
        if self.place_exc is not None:
            raise self.place_exc
        reply = fake_trade("new01")
        reply.contract = contract
        if isinstance(order, FakeStockOrder):
            reply.order.__dict__.update({k: v for k, v in order.kw.items() if k != "price"})
            reply.status.order_quantity = order.kw["quantity"]
        return reply

    def list_trades(self):
        return list(self.trades)

    def update_status(self, account):
        self.update_calls += 1
        if self.update_exc is not None:
            raise self.update_exc

    def cancel_order(self, trade, timeout=None):
        self.cancel_calls.append((trade, timeout))
        if self.cancel_exc is not None:
            raise self.cancel_exc
        return trade


class LoginApi:
    """Shioaji(simulation=...) stand-in counting logins / logouts (session.open force, M3 P1-3)."""
    logins = 0
    logouts = 0

    def __init__(self, simulation=True):
        self.simulation = simulation

    def login(self, api_key, secret_key, subscribe_trade=True):
        LoginApi.logins += 1
        return []

    def logout(self):
        LoginApi.logouts += 1

    def fetch_contracts(self, contract_download=True, contracts_timeout=None):
        return None


class FakeStockOrder:
    created = []

    def __init__(self, **kw):
        FakeStockOrder.created.append(kw)
        self.kw = kw


class OrderOutcomeUnknownError(Exception):  # Shioaji's HTTP 409 class name
    pass


class StubSidecar:
    def __init__(self, tier="sim"):
        self.tier, self.options, self.events, self.invalid = tier, {"max_sessions": 4}, [], []

    def emit(self, method, params, droppable=False):
        self.events.append((method, sc_mod.to_wire(params)))

    def note_invalid_event(self, method, reason):
        self.invalid.append((method, reason))


class CallbackApi:
    """Captures the SDK callback registrations of ShioajiBroker._register_callbacks."""

    def __init__(self):
        self.callbacks = {}

    def __getattr__(self, name):
        if name.startswith("set_") and name.endswith("_callback"):
            return lambda cb: self.callbacks.__setitem__(name, cb)
        raise AttributeError(name)


class ToWireTest(unittest.TestCase):
    def test_plain_decimal_strings(self):
        cases = {"612.50": "612.5", "1.5e-07": "0.00000015", "1E+3": "1000", "-0.0": "0", "0E-8": "0",
                 "007.250": "7.25", "-12.0400": "-12.04", "1e+16": "10000000000000000", "+3": "3", ".5": "0.5",
                 "nan": None, "inf": None, "1e5x": None, "": None, "1.2.3": None, "--1": None}
        for raw, want in cases.items():
            self.assertEqual(sc_mod.plain_decimal(raw), want, raw)

    def test_numbers(self):
        w = sc_mod.to_wire
        self.assertEqual(w(D("2260.00")), "2260")
        self.assertEqual(w(D("0.000010")), "0.00001")
        self.assertEqual(w(D("1.23E+5")), "123000")
        self.assertEqual(w(D("-0.00")), "0")
        self.assertIsNone(w(D("NaN")))
        self.assertIsNone(w(D("-Infinity")))
        self.assertIsNone(w(D("1E+999999")))  # absurd exponent: refused instead of a 1 MB string
        self.assertEqual(w(1e-05), "0.00001")
        self.assertEqual(w(1.5e20), "150000000000000000000")
        self.assertEqual(w(612.5), "612.5")
        self.assertEqual(w(-0.0), "0")
        self.assertIsNone(w(float("nan")))
        self.assertIsNone(w(float("inf")))
        self.assertEqual(w(7), 7)
        self.assertIs(w(True), True)
        self.assertEqual(w(b"\x01\xff"), "01ff")
        self.assertEqual(w(datetime.date(2026, 12, 4)), "2026-12-04")

    def test_datetimes_always_carry_an_offset(self):
        """P1-3: naive SDK datetimes are Taipei wall time -> "+08:00"; aware ones keep their offset."""
        w = sc_mod.to_wire
        self.assertEqual(w(datetime.datetime(2026, 12, 4, 9, 1, 2, 123456)), "2026-12-04T09:01:02.123456+08:00")
        utc = datetime.timezone.utc
        self.assertEqual(w(datetime.datetime(2026, 12, 4, 1, 1, 2, tzinfo=utc)), "2026-12-04T01:01:02+00:00")
        ny = datetime.timezone(datetime.timedelta(hours=-5))
        self.assertEqual(w(datetime.datetime(2026, 12, 4, 1, 1, 2, tzinfo=ny)), "2026-12-04T01:01:02-05:00")
        self.assertEqual(w(datetime.time(9, 1, 2)), "09:01:02")  # a time of day stays as is
        self.assertEqual(w({"ts": [datetime.datetime(2026, 1, 2, 3, 4, 5)]}), {"ts": ["2026-01-02T03:04:05+08:00"]})

    def test_sdk_objects(self):
        wire = sc_mod.to_wire(fake_trade(deals=[FakeDeal("d1", D("2255.50"), 1, 17), FakeDeal("d2", 2255.5, 2, 18)]))
        assert_no_floats(self, wire)
        json.dumps(wire, allow_nan=False)  # strictly JSON-serialisable
        self.assertEqual(wire["contract"]["reference"], "2260")
        self.assertEqual(wire["contract"]["exchange"], "TSE")
        self.assertNotIn("_private", wire["contract"])
        self.assertEqual(wire["order"]["action"], "Buy")
        self.assertEqual(wire["order"]["price"], "2255.5")
        self.assertEqual(wire["status"]["status"], "PartFilled")
        self.assertEqual(wire["status"]["modified_price"], "0")
        self.assertEqual(wire["status"]["order_datetime"], "2026-12-04T09:01:02+08:00")  # P1-3: naive -> Taipei
        self.assertEqual(wire["status"]["deals"], [{"price": "2255.5", "quantity": 1, "seq": "d1", "ts": 17},
                                                  {"price": "2255.5", "quantity": 2, "seq": "d2", "ts": 18}])

    def test_generic_sequences_and_mappings(self):
        class Mapping:
            def keys(self):
                return ["a", "b"]

            def __getitem__(self, k):
                return {"a": D("1.10"), "b": [D("2"), 3]}[k]

        self.assertEqual(sc_mod.to_wire(DealsView([D("1.50"), 2])), ["1.5", 2])
        self.assertEqual(sc_mod.to_wire(Mapping()), {"a": "1.1", "b": ["2", 3]})
        self.assertEqual(sc_mod.to_wire({1: (D("3.0"),)}), {"1": ["3"]})
        self.assertEqual(sc_mod.to_wire(range(3)), [0, 1, 2])
        nested = []
        for _ in range(40):
            nested = [nested]
        json.dumps(sc_mod.to_wire(nested))  # depth-limited, never recursion errors


class SystemMaintenance(Exception):  # Shioaji class names (the mapping matches on names in the MRO)
    pass


class CaError(Exception):
    pass


class CaExpiredError(CaError):
    pass


class AccountNotSignError(Exception):
    pass


class WeirdOutcome(OrderOutcomeUnknownError, SystemMaintenance):  # "unknown" must win over "not sent"
    pass


class HttpError(Exception):
    def __init__(self, msg, status_code):
        Exception.__init__(self, msg)
        self.status_code = status_code


class SjHttpError(HttpError):  # an SDK-raised structured HTTP error
    pass


class ValidationError(ValueError):  # pydantic_core's class name collides with the SDK not-sent list
    pass


class ImpostorMaintenance(Exception):  # right NAME, wrong package
    pass


ImpostorMaintenance.__name__ = "SystemMaintenance"
# Stand-ins for SDK classes live under the shioaji package (M2 red-team P1-3 module-origin gate).
for _cls in (SystemMaintenance, CaError, CaExpiredError, AccountNotSignError, SjHttpError):
    _cls.__module__ = "shioaji.error"
ValidationError.__module__ = "pydantic_core._pydantic_core"


class SdkErrorTest(unittest.TestCase):
    def test_mutation_vs_query_mapping(self):
        timeout = TimeoutError("timed out after 30000 ms (order 4290)")
        e = sc_mod.sdk_error(timeout, mutation=True)
        self.assertEqual((e.code, e.data["retryable"], e.data["outcome_unknown"]), (-32005, False, True))
        self.assertEqual(e.data["exc_mro"][:2], ["TimeoutError", "OSError"])
        q = sc_mod.sdk_error(timeout, mutation=False)
        self.assertEqual((q.data["retryable"], q.data["outcome_unknown"]), (True, False))
        c = sc_mod.sdk_error(ConnectionResetError("reset"), mutation=True)
        self.assertEqual((c.code, c.data["retryable"], c.data["outcome_unknown"]), (-32000, False, True))
        u = sc_mod.sdk_error(OrderOutcomeUnknownError("409"), mutation=True)
        self.assertEqual((u.data["retryable"], u.data["outcome_unknown"]), (False, True))

    def test_red_team_p1_2_unknown_by_default(self):
        """Every mutation failure is outcome_unknown:true unless its class proves the request was never sent."""
        for exc in (ValueError("bad price"), RuntimeError("x"), KeyError("k"), Exception("generic"),
                    HttpError("server error", 500), HttpError("order 429 timed out", 504), WeirdOutcome("both")):
            err = sc_mod.sdk_error(exc, mutation=True)
            self.assertEqual((err.data["retryable"], err.data["outcome_unknown"]), (False, True), repr(exc))
        for exc in (SystemMaintenance("503"), CaExpiredError("expired"), CaError("ca"), AccountNotSignError("x"),
                    SjHttpError("too many", 429)):
            err = sc_mod.sdk_error(exc, mutation=True)
            self.assertEqual((err.data["retryable"], err.data["outcome_unknown"]), (False, False), repr(exc))
        self.assertEqual(sc_mod.sdk_error(HttpError("x", 429), mutation=True).data["status_code"], 429)

    def test_wave15_dead_session_metadata_does_not_prove_mutation_unsent(self):
        for exc in (HttpError("denied", 401), Exception("StatusCode: 401, Detail: Token is expired"),
                    ConnectionError("TOKEN IS EXPIRED"), RuntimeError("StatusCode: 401"),
                    type("TokenError", (Exception,), {})("expired")):
            err = sc_mod.sdk_error(exc)
            self.assertEqual(err.data["status_code"], 401)
            self.assertEqual(err.data["exc_type"], type(exc).__name__)
            self.assertIs(err.data["session_invalid"], True)
            self.assertIs(err.data["retryable"], False)
            self.assertIs(sc_mod.sdk_error(exc, mutation=True).data["outcome_unknown"], True)
        for exc in (RuntimeError("SolClient SessionNotEstablished"), ConnectionError("SESSION NOT ESTABLISHED"),
                    type("SessionNotEstablished", (Exception,), {})("down")):
            self.assertIs(sc_mod.sdk_error(exc).data["session_invalid"], True)
            self.assertIs(sc_mod.sdk_error(exc, mutation=True).data["outcome_unknown"], True)
        self.assertNotIn("session_invalid", sc_mod.sdk_error(ConnectionError("ordinary timeout")).data)

    def test_m2_p1_3_not_sent_requires_an_sdk_class(self):
        """M2 red-team P1-3: a not-sent class NAME from outside the shioaji package proves nothing."""
        for exc in (ValidationError("pydantic: 1 validation error"), ImpostorMaintenance("503"),
                    HttpError("non-SDK 429", 429)):
            err = sc_mod.sdk_error(exc, mutation=True)
            self.assertEqual((err.data["retryable"], err.data["outcome_unknown"]), (False, True), repr(exc))
        self.assertEqual(sc_mod.sdk_error(ImpostorMaintenance("x"), mutation=True).data["exc_type"],
                         "SystemMaintenance")
        sdk_validation = type("ValidationError", (ValueError,), {"__module__": "shioaji.error"})
        self.assertIs(sc_mod.sdk_error(sdk_validation("x"), mutation=True).data["outcome_unknown"], False)
        self.assertFalse(sc_mod.is_sdk_class(ValueError))
        self.assertTrue(sc_mod.is_sdk_class(SystemMaintenance))

    def test_m3_p2_6_sdk_module_is_anchored(self):
        for mod, ok in (("shioaji", True), ("shioaji.error", True), ("shioajix.error", False),
                        ("shioaji_fake", False), ("fake.shioaji", False)):
            cls = type("SystemMaintenance", (Exception,), {"__module__": mod})
            self.assertIs(sc_mod.is_sdk_class(cls), ok, mod)
            self.assertIs(sc_mod.sdk_error(cls("503"), mutation=True).data["outcome_unknown"], not ok, mod)

    def test_m2_p1_4_snapshot_ts_is_true_utc(self):
        """M2 red-team P1-4: Snapshot.ts (Taipei wall clock as naive epoch) -> true UTC ns on the wire."""
        utc_ns = 1796688000 * 10 ** 9  # 2026-12-07T01:20:00Z == 09:20 Taipei
        naive = utc_ns + 8 * 3600 * 10 ** 9
        self.assertEqual(sc_mod.snapshot_ts_to_utc_ns(naive), utc_ns)
        self.assertEqual(sc_mod.snapshot_ts_to_utc_ns(naive // 10 ** 6), utc_ns)  # ms magnitude
        self.assertEqual(sc_mod.snapshot_ts_to_utc_ns(naive // 10 ** 9), utc_ns)  # s magnitude
        self.assertEqual(sc_mod.snapshot_ts_to_utc_ns(str(naive)), utc_ns)
        for bad in (None, 0, -5, True, "12a", 1.5):
            self.assertIsNone(sc_mod.snapshot_ts_to_utc_ns(bad), bad)
        wire = sc_mod.snapshots_to_wire([{"code": "2330", "close": D("1050.5"), "ts": naive}])
        self.assertEqual(wire, [{"code": "2330", "close": "1050.5", "ts": utc_ns}])
        self.assertNotIn("status_code", sc_mod.sdk_error(ValueError("429"), mutation=True).data)  # text never parsed
        q = sc_mod.sdk_error(ValueError("bad"), mutation=False)  # read-only calls: never "unknown"
        self.assertEqual((q.data["retryable"], q.data["outcome_unknown"]), (False, False))

    def test_mutation_error_data_for_sidecar_refusals(self):
        self.assertEqual(sc_mod.mutation_error_data(-32602, None), {"retryable": False, "outcome_unknown": False})
        self.assertEqual(sc_mod.mutation_error_data(-32011, {"x": 1}),
                         {"x": 1, "retryable": False, "outcome_unknown": False})
        self.assertEqual(sc_mod.mutation_error_data(-32603, None)["outcome_unknown"], True)  # internal error
        self.assertEqual(sc_mod.mutation_error_data(-32040, None)["outcome_unknown"], True)
        kept = sc_mod.mutation_error_data(-32000, {"retryable": False, "outcome_unknown": True})
        self.assertIs(kept["outcome_unknown"], True)  # sdk_error() values are never overridden


class ShioajiBrokerUnitTest(unittest.TestCase):
    def setUp(self):
        FakeStockOrder.created = []
        self.stub = StubSidecar()
        self.broker = sc_mod.ShioajiBroker(self.stub)
        self.broker._sj = types.SimpleNamespace(StockOrder=FakeStockOrder, QuoteVersion=None)
        self.api = FakeApi()
        self.sid = "s" * 64
        self.broker.sessions[self.sid] = sc_mod._Session(self.sid, self.api, True, [])

    def place(self, **overrides):
        return self.broker.order_place(order_params(self.sid, **overrides))

    def test_order_place_passes_explicit_fields_verbatim(self):
        res = self.place(order_lot="IntradayOdd", quantity=37, price="612.5", time_in_force="ROD", timeout_ms=1500)
        self.assertEqual(len(FakeStockOrder.created), 1)
        kw = FakeStockOrder.created[0]
        self.assertEqual((kw["price"], kw["quantity"], kw["order_lot"], kw["price_type"], kw["order_cond"]),
                         ("612.5", 37, "IntradayOdd", "LMT", "Cash"))
        self.assertIsInstance(kw["price"], str)  # the decimal string reaches the SDK untouched
        self.assertEqual(self.api.place_calls[0][2], 1500)
        self.assertEqual((res["order_id"], res["status"], res["trade"]["order"]["price"]), ("new01", "PartFilled", "2255.5"))
        assert_no_floats(self, res)

    def test_missing_fields_never_reach_the_sdk(self):
        for field in REQUIRED_ORDER_FIELDS:
            params = order_params(self.sid)
            del params[field]
            with self.assertRaises(sc_mod.RpcError) as ctx:
                self.broker.order_place(params)
            self.assertEqual(ctx.exception.code, -32602, field)
        with self.assertRaises(sc_mod.RpcError):
            self.place(price_type="MKP")
        self.assertEqual((FakeStockOrder.created, self.api.place_calls), ([], []))

    def test_quantity_caps_never_reach_the_sdk(self):
        """P1-5: unit mix-up guard - nothing above 499 lots / 999 odd-lot shares is ever constructed or placed."""
        for lot, qty in (("Common", 500), ("Fixing", 777), ("Odd", 1000), ("IntradayOdd", 5000)):
            with self.assertRaises(sc_mod.RpcError) as ctx:
                self.place(order_lot=lot, quantity=qty)
            self.assertEqual(ctx.exception.code, -32602, (lot, qty))
        self.assertEqual((FakeStockOrder.created, self.api.place_calls), ([], []))
        self.place(order_lot="Common", quantity=499)
        self.place(order_lot="IntradayOdd", quantity=999)
        self.assertEqual([kw["quantity"] for kw in FakeStockOrder.created], [499, 999])

    def test_quote_callbacks_require_simtrade_and_zone(self):
        """P1-3: evt.tick / evt.bidask carry a required top-level simtrade; a quote without one is dropped."""
        stub = StubSidecar()
        broker = sc_mod.ShioajiBroker(stub)
        api = CallbackApi()
        broker._register_callbacks(sc_mod._Session("s" * 64, api, True, []))
        on_tick, on_bidask = api.callbacks["set_on_tick_stk_v1_callback"], api.callbacks["set_on_bidask_stk_v1_callback"]
        naive = datetime.datetime(2026, 12, 7, 9, 0, 1, 500000)
        on_tick("TSE", FakeOrderObj(code="2330", close=D("612.50"), simtrade=False, intraday_odd=False, datetime=naive))
        on_tick("TSE", FakeOrderObj(code="2330", close=D("700"), simtrade=True, intraday_odd=True, datetime=naive))
        on_tick("TSE", FakeOrderObj(code="2330", close=D("1"), datetime=naive))  # no flag -> dropped
        on_tick("TSE", FakeOrderObj(code="2330", close=D("1"), simtrade="false", datetime=naive))  # not a bool
        on_bidask("TSE", FakeOrderObj(code="2330", bid_price=[D("612")], simtrade=0, datetime=naive))
        on_bidask("TSE", FakeOrderObj(code="2330", bid_price=[D("612")], simtrade=None, datetime=naive))
        ticks = [p for m, p in stub.events if m == "evt.tick"]
        books = [p for m, p in stub.events if m == "evt.bidask"]
        self.assertEqual([(t["simtrade"], t["intraday_odd"], t["tick"]["close"]) for t in ticks],
                         [(False, False, "612.5"), (True, True, "700")])
        self.assertTrue(all(t["tick"]["datetime"] == "2026-12-07T09:00:01.500000+08:00" for t in ticks))
        self.assertEqual([(b["simtrade"], b["bidask"]["bid_price"]) for b in books], [(False, ["612"])])
        self.assertEqual(stub.invalid, [("evt.tick", "missing simtrade flag")] * 2 + [("evt.bidask", "missing simtrade flag")])

    def test_place_failures_are_never_retryable(self):
        for exc, code, unknown in ((TimeoutError("t"), -32005, True), (ConnectionAbortedError("c"), -32000, True),
                                   (OrderOutcomeUnknownError("409"), -32000, True), (RuntimeError("x"), -32000, True),
                                   (SystemMaintenance("503"), -32000, False), (CaExpiredError("ca"), -32000, False),
                                   (AccountNotSignError("unsigned"), -32000, False)):
            self.api.place_exc = exc
            with self.assertRaises(sc_mod.RpcError) as ctx:
                self.place()
            self.assertEqual(ctx.exception.code, code, exc)
            self.assertIs(ctx.exception.data["retryable"], False, exc)
            self.assertIs(ctx.exception.data["outcome_unknown"], unknown, exc)

    def test_r17_status_tokens_survive_sdk_conversion(self):
        trade = fake_trade()
        trade.status.deal_quantity = 0
        for token in (FakeStatus.PendingSubmit, FakeStatus.PreSubmitted, FakeStatus.Submitted, "NewState"):
            trade.status.status = token
            wire = self.broker._trade_to_wire(trade, is_us=False)
            self.assertEqual(wire["status"], getattr(token, "value", token))
            self.assertEqual(wire["trade"]["status"]["status"], wire["status"])
            self.assertFalse(wire.get("deal_conflict"))

    def test_r27_sync_requires_explicit_ownership_even_for_a_zero_fill_cancel(self):
        for kind in ("S", "H"):
            acct = dict(account_type=kind, broker_id="9A95", account_id="0000001")
            for missing in (None, "account", "account_type", "account_id", "broker_id"):
                with self.subTest(kind=kind, missing=missing):
                    row = fake_trade()
                    row.status.status, row.status.deal_quantity, row.status.cancel_quantity = "Cancelled", 0, 3
                    if missing != "account":
                        row.order.account = FakeOrderObj(**{k: v for k, v in acct.items() if k != missing})
                    self.api.trades = [row]
                    wire = self.broker.order_sync({"session_id": self.sid})["trades"][0]
                    owner = wire["trade"]["order"]["account"]
                    self.assertEqual(set(owner), set(acct))
                    if missing:
                        self.assertTrue(wire["identity_conflict"])
                        self.assertTrue(wire["trade"]["status"]["identity_conflict"])
                        self.assertTrue(wire["unverified_cancel"])
                        self.assertEqual(wire["status"], "Unknown")
                        self.assertEqual(wire["trade"]["status"]["raw_status"], "Cancelled")
                        self.assertIsNone(owner["account_id" if missing == "account" else missing])
                    else:
                        self.assertEqual(owner, acct)
                        self.assertFalse(wire.get("identity_conflict"))
                        self.assertEqual(wire["status"], "Cancelled")

    def test_r27_sync_simulation_only_waives_an_unconfigured_branch(self):
        del self.api.stock_account.broker_id
        params = {"session_id": self.sid}
        wire = self.broker.order_sync(params)["trades"][0]
        self.assertIsNone(wire["trade"]["order"]["account"]["broker_id"])
        self.assertFalse(wire.get("identity_conflict"))
        self.broker.sessions[self.sid].simulation = False
        self.assertTrue(self.broker.order_sync(params)["trades"][0]["identity_conflict"])
        self.broker.sessions[self.sid].simulation = True
        self.api.stock_account.account_id = " "
        self.assertTrue(self.broker.order_sync(params)["trades"][0]["identity_conflict"])

    def test_r27_single_snapshot_requires_the_requested_code(self):
        self.api.contracts = FakeOrderObj(get=lambda code, **kw: FakeContract(code))
        for region, symbol in (("TW", "2330"), ("US", "AAPL")):
            params = dict(session_id=self.sid, region=region, codes=[symbol])
            for bad in ({}, {"code": ""}, {"code": "   "}, {"code": None}, {"code": 2330}, {"code": "OTHER"}):
                with self.subTest(region=region, bad=bad):
                    self.api.snapshots = lambda *args, **kw: [bad]
                    with self.assertRaises(sc_mod.RpcError) as error:
                        self.broker.quote_snapshots(params)
                    self.assertEqual(error.exception.code, sc_mod.SDK_ERROR)
            self.api.snapshots = lambda *args, **kw: [{"code": symbol}, {"code": symbol}]
            with self.assertRaises(sc_mod.RpcError):
                self.broker.quote_snapshots(params)
            self.api.snapshots = lambda *args, **kw: []
            no_quote = self.broker.quote_snapshots(params)
            self.assertEqual(no_quote["snapshots"], [])
            self.assertNotIn("missing", no_quote)
            self.assertEqual(no_quote["snapshot_issues"]["missing_codes"], [symbol])
            self.api.snapshots = lambda *args, **kw: [{"code": symbol}]
            self.assertEqual(self.broker.quote_snapshots(params)["snapshots"], [{"code": symbol}])

    def test_d12_f4_batch_keeps_only_unambiguous_requested_snapshots(self):
        self.api.contracts = FakeOrderObj(get=lambda code, **kw: None if code == "MISS" else FakeContract(code))
        for region, symbol, alias, good, other in (("TW", "2330", " 2330.tw ", "0050", "2317"),
                                                   ("US", "AAPL", " aapl ", "MSFT", "AMD")):
            with self.subTest(region=region):
                absent = "9999" if region == "TW" else "ZZZZ"
                params = dict(session_id=self.sid, region=region, codes=[symbol, good, other, absent, "MISS"], skip_missing=True)
                clean = [{"code": other, "close": "100"}, {"code": good, "close": "101"}]
                rows = [{"code": symbol}, clean[0], {}, {"code": " "}, {"code": None}, "bad row",
                        {"code": alias}, {"code": 2330}, clean[1]]
                self.api.snapshots = lambda *args, **kw: rows
                issues = dict(missing_codes=[symbol, absent], duplicate_codes=[symbol],
                              missing_count=2, duplicate_count=1, malformed_count=5)
                expected = {"snapshots": clean, "missing": ["MISS"], "snapshot_issues": issues}
                self.assertEqual(self.broker.quote_snapshots(params), expected)
                rows.append({"code": symbol})  # A third occurrence must not reinstate the first.
                self.assertEqual(self.broker.quote_snapshots(params), expected)
                for invalid in (rows + [{"code": "OTHER"}], rows + [{"code": "MISS"}], {"code": symbol}):
                    self.api.snapshots = lambda *args, **kw: invalid
                    with self.assertRaises(sc_mod.RpcError) as error:
                        self.broker.quote_snapshots(params)
                    self.assertEqual(error.exception.code, sc_mod.SDK_ERROR)
                self.api.snapshots = lambda *args, **kw: clean
                empty = dict(missing_codes=[], duplicate_codes=[], missing_count=0, duplicate_count=0, malformed_count=0)
                recovered = self.broker.quote_snapshots(dict(params, codes=[good, other], skip_missing=False))
                self.assertEqual(recovered, {"snapshots": clean, "snapshot_issues": empty})
                unknown = self.broker.quote_snapshots(dict(params, codes=["MISS"]))
                self.assertEqual(unknown, {"snapshots": [], "missing": ["MISS"], "snapshot_issues": empty})

    def test_r30_tw_autocancel_requires_explicit_zero_fill_evidence(self):
        missing = object()
        for tif in ("IOC", "FOK"):
            for quantity in (missing, None, 0):
                for deals in (missing, None, []):
                    with self.subTest(tif=tif, quantity=quantity, deals=deals):
                        trade = fake_trade()
                        trade.order.quantity, trade.order.time_in_force = 10, tif
                        trade.status.status, trade.status.order_quantity = "Cancelled", 0
                        for name, value in (("deal_quantity", quantity), ("deals", deals)):
                            if value is missing:
                                delattr(trade.status, name)
                            else:
                                setattr(trade.status, name, value)
                        wire = self.broker._trade_to_wire(trade, is_us=False)
                        status = wire["trade"]["status"]
                        verified = quantity == 0 or deals == []
                        for source in (wire, status):
                            self.assertEqual(source["status"], "Cancelled" if verified else "Unknown")
                            self.assertEqual(source.get("unverified_cancel", False), not verified)
                        if not verified:
                            self.assertEqual(status["raw_status"], "Cancelled")

    def test_r29_tw_autocancel_needs_no_fills_and_explicit_zero_remaining(self):
        for tif in ("IOC", "FOK"):
            for state, dealt, remaining, cancelled, expected in (
                    ("Cancelled", 3, 0, None, False), ("Cancelled", 3, 0, 0, False),
                    ("Cancelled", 0, None, None, False), ("Cancelled", 0, 1, 0, False),
                    ("Expired", 0, 0, None, False), ("Cancelled", 0, 0, None, True),
                    ("Cancelled", 0, "0.00", 0, True), ("Cancelled", 3, 0, 7, True)):
                with self.subTest(tif=tif, state=state, dealt=dealt, remaining=remaining, cancelled=cancelled):
                    t = fake_trade()
                    t.order.quantity, t.order.time_in_force = 10, tif
                    t.status.status, t.status.deal_quantity = state, dealt
                    if remaining is None:
                        del t.status.order_quantity
                    else:
                        t.status.order_quantity = remaining
                    if cancelled is None:
                        del t.status.cancel_quantity
                    else:
                        t.status.cancel_quantity = cancelled
                    wire = self.broker._trade_to_wire(t, is_us=False)
                    status = wire["trade"]["status"]
                    self.assertEqual(wire["status"], state if expected else "Unknown")
                    self.assertEqual(status["status"], wire["status"])
                    self.assertEqual(bool(wire.get("unverified_cancel")), not expected)
                    self.assertEqual(bool(status.get("unverified_cancel")), not expected)
                    self.assertEqual(wire["deal_quantity"], dealt)
                    if not expected:
                        self.assertEqual(status["raw_status"], state)

    def test_r29_autocancel_cannot_ignore_deals_or_borrow_a_top_level_zero(self):
        t = fake_trade(deals=[FakeDeal("one", D("100"), 3, 17)])
        t.order.quantity, t.order.time_in_force = 10, "IOC"
        t.status.status, t.status.deal_quantity, t.status.order_quantity = "Cancelled", 0, 0
        self.assertTrue(self.broker._trade_to_wire(t, is_us=False)["unverified_cancel"])
        t.status.deals = []
        wire = self.broker._trade_to_wire(t, is_us=False)
        self.assertEqual(wire["status"], "Cancelled")
        del wire["trade"]["status"]["order_quantity"]
        self.assertTrue(self.broker._enforce_cancel_evidence_on_wire(wire, False)["unverified_cancel"])

    def test_r28_hour_only_offsets_match_the_same_utc_deal(self):
        base = {"seq": "one", "quantity": 1, "price": "100", "ts": "2026-12-15T15:00:00Z"}
        for alias in ("2026-12-15T10:00:00-05", "2026-12-15T10:00:00-0500",
                      "2026-12-15T10:00:00-05:00", "2026-12-16T00:00:00+09"):
            with self.subTest(alias=alias):
                self.assertEqual(self.broker._norm_deal_ts_ms(alias), "1797346800000")
                for us in (False, True):
                    wire = self.broker._trade_to_wire(fake_trade(deals=[base, dict(base, ts=alias)]), is_us=us)
                    self.assertFalse(wire.get("deal_conflict"))
                    self.assertEqual(wire["priced_filled_qty"], "1")
        for invalid in ("-5", "-24", "+0x", "+010"):
            self.assertIsNone(self.broker._iso_epoch_ms("2026-12-15T10:00:00" + invalid, require_zone=True))

    def test_r27_duplicate_deal_timestamps_compare_the_utc_instant(self):
        for us in (False, True):
            base = {"seq": "one", "quantity": 1, "price": "100", "ts": "2026-12-15T15:00:00.123Z"}
            for alias in ("2026-12-15T10:00:00.123-05:00", "2026-12-16T00:00:00.123000+0900",
                          1797346800123, "1797346800.123"):
                with self.subTest(us=us, alias=alias):
                    t = fake_trade(deals=[base, dict(base, ts=alias)])
                    wire = self.broker._trade_to_wire(t, is_us=us)
                    self.assertFalse(wire.get("deal_conflict"))
                    self.assertEqual(wire["priced_filled_qty"], "1")
                    self.assertEqual(wire["trade"]["status"]["deals"][0]["ts"], base["ts"])
            t = fake_trade(deals=[base, dict(base, ts="2026-12-15T10:00:00.124-05:00")])
            self.assertTrue(self.broker._trade_to_wire(t, is_us=us)["deal_conflict"])

    def test_r26_preserve_price_evidence_and_quantity_for_the_checked_cancel(self):
        for us in (False, True):
            t = fake_trade(deals=[FakeDeal("A", D("99"), 2, 1733272862), FakeDeal("B", D("102"), 1, 1733272863)])
            t.order.quantity = t.status.order_quantity = 10
            t.status.deal_quantity, t.status.avg_price = 3, D("101")
            wire = self.broker._trade_to_wire(t, is_us=us)
            assert_no_floats(self, wire)
            status = wire["trade"]["status"]
            self.assertEqual(status["avg_price"], "101")
            self.assertEqual([(d["seq"], d["quantity"], d["price"]) for d in status["deals"]],
                             [("A", 2, "99"), ("B", 1, "102")])
            for src in (wire, status):
                self.assertEqual(src["deal_quantity"], 3)
                self.assertEqual(src["priced_filled_qty"], "3")
                self.assertFalse(src.get("deal_conflict"))
                self.assertFalse(src.get("deal_data_anomaly"))
                self.assertFalse(src.get("unverified_cancel"))
            # A genuine quantity contradiction must remain visible even with disagreeing averages.
            t.order.avg_price = D("100")
            t.status.cancel_quantity = 8
            bad = self.broker._trade_to_wire(t, is_us=us)
            for src in (bad, bad["trade"]["status"]):
                self.assertTrue(src["price_conflict"])
                self.assertTrue(src["deal_conflict"])
                self.assertTrue(src["deal_data_anomaly"])
                self.assertTrue(src["unverified_cancel"])
                self.assertNotIn("priced_filled_qty", src)

    def test_r26_retransmissions_keep_original_timestamps_for_independent_validation(self):
        for us in (False, True):
            for first in (None, 1733272862):
                for last in (1733272862000, 1733272862000000, 1733272862000000000):
                    t = fake_trade(deals=[FakeDeal("A", D("100"), 1, first), FakeDeal("A", D("100"), 1, last)])
                    t.status.avg_price = D("100")
                    wire = self.broker._trade_to_wire(t, is_us=us)
                    self.assertEqual(wire["status"], "PartFilled")
                    self.assertFalse(wire.get("deal_conflict"))
                    self.assertEqual(wire["priced_filled_qty"], "1")
                    self.assertEqual([d.get("ts") for d in wire["trade"]["status"]["deals"]], [first, last])

    def test_r26_weighted_average_dispute_is_a_price_lock_without_a_quantity_conflict(self):
        for us in (False, True):
            t = fake_trade(deals=[FakeDeal("A", D("99"), 2, 1733272862), FakeDeal("B", D("102"), 1, 1733272863)])
            t.order.quantity = t.status.order_quantity = 10
            t.status.deal_quantity = 3
            t.status.avg_price = D("101")
            wire = self.broker._trade_to_wire(t, is_us=us)
            assert_no_floats(self, wire)
            for src in (wire, wire["trade"]["status"]):
                self.assertEqual(src["status"], "Unknown")
                self.assertTrue(src["price_conflict"])
                self.assertTrue(src["unproven_working"])
                self.assertEqual(src["deal_quantity"], 3)
                self.assertEqual(src["priced_filled_qty"], "3")
                for flag in ("deal_conflict", "deal_data_anomaly", "identity_conflict", "unverified_cancel"):
                    self.assertFalse(src.get(flag))
            self.assertEqual(wire["trade"]["status"]["raw_status"], "PartFilled")
            t.status.avg_price = D("100")
            good = self.broker._trade_to_wire(t, is_us=us)
            self.assertEqual(good["status"], "PartFilled")
            self.assertFalse(good.get("price_conflict"))
            t.order.avg_price = D("101")
            divergent = self.broker._trade_to_wire(t, is_us=us)
            self.assertTrue(divergent["price_conflict"])
            self.assertFalse(divergent.get("deal_conflict"))

    def test_r26_only_complete_breakdowns_can_dispute_the_average_at_sdk_precision(self):
        t = fake_trade(deals=[FakeDeal("A", D("100"), 2, 1733272862), FakeDeal("B", D("101"), 1, 1733272863)])
        t.order.quantity = t.status.order_quantity = 10
        t.status.deal_quantity = 3
        t.status.avg_price = D("100.333333")
        self.assertFalse(self.broker._trade_to_wire(t, is_us=True).get("price_conflict"))
        self.assertTrue(self.broker._trade_to_wire(t, is_us=False)["price_conflict"])
        t.status.avg_price = D("100.33333333")
        self.assertFalse(self.broker._trade_to_wire(t, is_us=False).get("price_conflict"))
        for cumulative in (2, 4):
            t.status.deal_quantity, t.status.avg_price = cumulative, D("99")
            self.assertFalse(self.broker._trade_to_wire(t, is_us=True).get("price_conflict"))

    def test_r26_same_sequence_rejects_a_time_change_but_allows_timestamp_backfill(self):
        for us in (False, True):
            for first in (None, 1733272862):
                a = {"seq": 0, "quantity": 2, "price": 99, "ts": first}
                b = {"seq": "B", "quantity": 1, "price": 102, "ts": 1733272863}
                same = {"seqno": "0", "quantity": 2, "price": 99, "ts": 1733272862000000000}
                t = fake_trade(deals=[a, b, same, dict(a, ts=1733272864)])
                t.order.quantity = t.status.order_quantity = 10
                t.status.deal_quantity, t.status.avg_price = 3, D("100")
                wire = self.broker._trade_to_wire(t, is_us=us)
                for src in (wire, wire["trade"]["status"]):
                    self.assertEqual(src["status"], "Unknown")
                    self.assertTrue(src["deal_data_anomaly"])
                    self.assertTrue(src["deal_conflict"])
                    self.assertFalse(src.get("price_conflict"))
                    self.assertNotIn("priced_filled_qty", src)
                    self.assertEqual(src["deal_quantity"], 3)
                t.status.deals = [a, b, same]
                clean = self.broker._trade_to_wire(t, is_us=us)
                self.assertFalse(clean.get("deal_conflict"))
                self.assertEqual(clean["priced_filled_qty"], "3")
                self.assertEqual(clean["status"], "PartFilled")

    def test_r26_cancel_preserves_the_price_dispute_without_tainting_a_clean_reply(self):
        t = fake_trade(deals=[FakeDeal("A", D("100"), 3, 1733272862)])
        t.order.quantity = t.status.order_quantity = 10
        t.order.account = self.api.stock_account
        t.status.deal_quantity, t.status.avg_price = 3, D("101")
        self.api.trades = [t]

        def cancel(row, timeout):
            self.api.cancel_calls.append((row, timeout))
            row.status.status, row.status.cancel_quantity, row.status.avg_price = "Cancelled", 7, D("100")
            return row

        self.api.cancel_order = cancel
        reply = self.broker.order_cancel({"session_id": self.sid, "order_id": "ab12"})
        self.assertEqual(len(self.api.cancel_calls), 1)
        self.assertTrue(reply["cancel_dispatched"])
        self.assertEqual(reply["status"], "Cancelled")
        self.assertTrue(reply["cancel_evidence"]["price_conflict"])
        self.assertFalse(reply["cancel_evidence"].get("deal_conflict"))
        for flag in ("price_conflict", "deal_conflict", "unverified_cancel", "cancel_evidence_conflict"):
            self.assertFalse(reply.get(flag))

    def test_r21_duplicate_deals_never_raise_the_cumulative_floor_and_clean_poll_recovers(self):
        for is_us, qty in ((False, 4), (True, 4), (True, D("4.5"))):
            for explicit in (True, False):
                with self.subTest(is_us=is_us, qty=qty, explicit=explicit):
                    deal = {"price": D("100"), "quantity": qty}
                    t = fake_trade(deals=[deal, dict(deal)])
                    t.order.quantity = t.status.order_quantity = 10
                    t.status.deal_quantity = qty if explicit else None
                    t.status.avg_price = D("100")
                    w = self.broker._trade_to_wire(t, is_us=is_us)
                    self.assertEqual(len(w["trade"]["status"]["deals"]), 2)
                    for src in (w, w["trade"]["status"]):
                        self.assertEqual(src["status"], "Unknown")
                        for flag in ("deal_conflict", "deal_data_anomaly", "unproven_working"):
                            self.assertTrue(src[flag])
                        self.assertFalse(src.get("unverified_cancel"))
                        self.assertFalse(src.get("cancel_evidence_conflict"))
                        # deal_quantity is the wire's exact cumulative quantity, in broker units.
                        self.assertEqual(D(src.get("deal_quantity") or 0), qty if explicit else 0)
                        self.assertNotIn("priced_filled_qty", src)
                    if explicit:
                        self.assertNotEqual(w["trade"]["status"].get("status_detail"), "partial_without_fill")
                    assert_no_floats(self, w)

                    t.status.deals, t.status.deal_quantity = [deal], qty
                    good = self.broker._trade_to_wire(t, is_us=is_us)
                    for src in (good, good["trade"]["status"]):
                        self.assertEqual(src["status"], "PartFilled")
                        self.assertEqual(D(src["deal_quantity"]), qty)
                        self.assertEqual(D(src["priced_filled_qty"]), qty)
                        for flag in ("deal_conflict", "deal_data_anomaly", "unproven_working", "unverified_cancel"):
                            self.assertFalse(src.get(flag))
                    t.status.status, t.status.cancel_quantity = "Cancelled", 10 - qty
                    done = self.broker._trade_to_wire(t, is_us=is_us)
                    self.assertEqual(done["status"], "Cancelled")
                    self.assertFalse(done.get("unverified_cancel"))
                    self.assertEqual(D(done["cancel_quantity"]) + D(done["deal_quantity"]), 10)

    def test_r21_anonymous_excess_and_corrupt_sequences_are_distinct_from_proven_fills(self):
        deal = {"price": 100, "quantity": 4}
        for rows in ([deal, dict(deal, seq="A")], [deal, dict(deal, price=99)],
                     [dict(deal, seq="A"), dict(deal, seq="B"), dict(deal, seq="B", price=99)]):
            t = fake_trade(deals=rows)
            t.order.quantity = t.status.order_quantity = 10
            t.status.deal_quantity = 4
            w = self.broker._trade_to_wire(t, is_us=True)
            self.assertTrue(w["deal_data_anomaly"])
            self.assertTrue(w["deal_conflict"])
            self.assertEqual(w["deal_quantity"], 4)
            self.assertNotIn("priced_filled_qty", w)
        t.status.deals = [deal, dict(deal)]
        t.status.deal_quantity = 8
        good = self.broker._trade_to_wire(t, is_us=True)
        self.assertEqual(good["priced_filled_qty"], "8")
        self.assertFalse(good.get("deal_conflict"))
        t.status.deal_quantity = 4
        t.status.deals = [dict(deal, seq=0), dict(deal, seqno=0)]
        self.assertEqual(self.broker._trade_to_wire(t, is_us=True)["priced_filled_qty"], "4")

    def test_r21_unsent_check_with_bad_deals_does_not_imply_cancel_ambiguity(self):
        t = fake_trade(deals=[{"quantity": 1, "price": 100}] * 2)
        wire = {"trade": sc_mod.trade_to_slim_wire(t), "cancel_dispatched": False, "cancel_verified": False}
        observed = self.broker._enforce_cancel_evidence_on_wire(wire, False)
        self.assertTrue(observed["deal_data_anomaly"])
        self.assertEqual(observed["trade"]["status"]["deal_quantity"], 1)
        self.assertFalse(observed.get("unverified_cancel"))
        self.assertFalse(observed.get("cancel_evidence_conflict"))

    def test_r19_unpriced_deal_vetoes_stale_average_until_same_sequence_backfill(self):
        for is_us in (False, True):
            for cumulative in (None, 0, 1, 2):
                for missing in ({}, {"price": None}, {"price": 0}):
                    with self.subTest(is_us=is_us, cumulative=cumulative, missing=missing):
                        t = fake_trade(deals=[{"seq": "A", "quantity": 1, "price": D("90")},
                                              {"seqno": "B", "quantity": 1, **missing}])
                        t.status.deal_quantity = cumulative
                        t.status.avg_price = D("90")
                        w = self.broker._trade_to_wire(t, is_us=is_us)
                        status = w["trade"]["status"]
                        self.assertEqual(w["status"], "PartFilled")
                        self.assertEqual(w["deal_quantity"], cumulative)
                        self.assertEqual(status["raw_avg_price"], "90")
                        self.assertNotIn("avg_price", status)
                        self.assertFalse(w.get("deal_conflict"))
                        self.assertFalse(w.get("unverified_cancel"))
                        self.assertEqual(status["deals"][1]["seqno"], "B")
                        for src in (status, w):
                            self.assertTrue(src["unpriced_deals_present"])
                            self.assertEqual(src["priced_filled_qty"], "1")
                            self.assertEqual((src["deal_min_price"], src["deal_max_price"]), ("90", "90"))
                        t.status.deals = status["deals"] + [{"seq": "B", "quantity": 1, "price": D("100")}]
                        t.status.avg_price = D("95")
                        fixed = self.broker._trade_to_wire(t, is_us=is_us)
                        self.assertEqual(fixed["priced_filled_qty"], "2")
                        self.assertEqual(fixed["deal_max_price"], "100")
                        self.assertEqual(fixed["trade"]["status"]["avg_price"], "95")
                        self.assertFalse(fixed.get("unpriced_deals_present"))
                        assert_no_floats(self, fixed)

        t = fake_trade(deals=[{"seq": "A", "quantity": "0.5", "price": D("90")},
                              {"seq": "B", "quantity": "0.25"}])
        t.status.deal_quantity, t.status.avg_price = D("0.75"), D("90")
        t.status.status, t.status.cancel_quantity = "Cancelled", D("2.25")
        w = self.broker._trade_to_wire(t, is_us=True)
        self.assertEqual(w["priced_filled_qty"], "0.5")
        self.assertTrue(w["unpriced_deals_present"])
        self.assertTrue(w["unverified_cancel"])
        self.assertEqual(w["status"], "Unknown")

        t = fake_trade(deals=[{"seqno": "B"}])
        t.status.avg_price = D("90")
        w = self.broker._trade_to_wire(t, is_us=False)
        self.assertTrue(w["deal_data_anomaly"])
        self.assertTrue(w["unpriced_deals_present"])
        self.assertNotIn("avg_price", w["trade"]["status"])
        self.assertFalse(w.get("unverified_cancel"))

    def test_r19_price_observations_do_not_inherit_prior_transition_or_wire_conflicts(self):
        for prices in (("100", "99", "99", "99"), ("100", "99", "100", "99")):
            t = fake_trade()
            snapshots = []
            for price in prices:
                t.status.avg_price = D(price)
                t.status.deals = [FakeDeal("A", D(price), 1, 1)]
                snapshots.append(self.broker._trade_to_wire(t, is_us=False))
            self.assertEqual(tuple(w["trade"]["status"]["avg_price"] for w in snapshots), prices)
            for w, price in zip(snapshots, prices):
                self.assertFalse(w.get("price_conflict"))
                self.assertEqual(w["deal_min_price"], price)
                self.assertEqual(w["deal_max_price"], price)
            t.order.avg_price = D("101")
            self.assertTrue(self.broker._trade_to_wire(t, is_us=False)["price_conflict"])
            del t.order.avg_price
            self.assertFalse(self.broker._trade_to_wire(t, is_us=False).get("price_conflict"))

    def test_r19_unordered_limit_violations_survive_exact_wire_serialization(self):
        for low, high in (("99", "101"), ("99.99999999", "100.00000001")):
            for action in ("Buy", "Sell"):
                t = fake_trade(deals=[{"quantity": 5, "price": D(high), "ts": 1733272862},
                                      {"quantity": 5, "price": D(low)}])
                t.order.action, t.order.price, t.order.quantity = action, D("100"), 10
                t.status.status, t.status.deal_quantity, t.status.avg_price = "Filled", 10, D("100")
                w = self.broker._trade_to_wire(t, is_us=True)
                self.assertEqual(w["status"], "Filled")
                for src in (w, w["trade"]["status"]):
                    self.assertEqual(src["deal_min_price"], low)
                    self.assertEqual(src["deal_max_price"], high)
                    self.assertEqual(src["priced_filled_qty"], "10")
                assert_no_floats(self, w)

    def test_r19_undated_rejection_and_reused_id_remain_distinct_observations(self):
        t = fake_trade()
        del t.status.order_datetime
        t.status.status, t.status.deal_quantity = "Rejected", 0
        refused = self.broker._trade_to_wire(t, is_us=False)
        t.status.status, t.order.action = "Submitted", "Sell"
        reused = self.broker._trade_to_wire(t, is_us=False)
        self.assertEqual(refused["order_id"], reused["order_id"])
        self.assertEqual((refused["status"], reused["status"]), ("Rejected", "Submitted"))
        self.assertNotEqual(refused["trade"]["order"]["action"], reused["trade"]["order"]["action"])
        for w in (refused, reused):
            self.assertNotIn("trade_date", w["trade"]["order"])
            self.assertNotIn("order_datetime", w["trade"]["status"])
            self.assertFalse(w.get("identity_conflict"))

    def test_r19_malformed_working_deals_do_not_create_cancel_locks_and_clear_on_next_poll(self):
        for is_us in (False, True):
            for broken in (123, [None], [{"quantity": "bad"}], [{"quantity": 1, "price": "-1"}],
                           [{"quantity": 1, "price": "99.000000001"}]):
                t = fake_trade()
                t.status.deal_quantity = 0
                t.status.deals = broken
                for token in ("Submitted", "Working", "PartFilled", "PendingCancel", "Cancelled", "Expired"):
                    with self.subTest(token=token, broken=broken):
                        t.status.status = token
                        w = self.broker._trade_to_wire(t, is_us=is_us)
                        self.assertEqual(w["status"], "Unknown")
                        self.assertEqual(w["trade"]["status"]["raw_status"], token)
                        for src in (w, w["trade"]["status"]):
                            self.assertTrue(src["deal_data_anomaly"])
                            self.assertTrue(src["deal_conflict"])
                            self.assertTrue(src["unproven_working"])
                            self.assertEqual(bool(src.get("unverified_cancel")), token in ("PendingCancel", "Cancelled", "Expired"))
                t.status.status, t.status.deals = "Submitted", []
                good = self.broker._trade_to_wire(t, is_us=is_us)
                self.assertEqual(good["status"], "Submitted")
                for key in ("deal_data_anomaly", "deal_conflict", "unverified_cancel", "unproven_working"):
                    self.assertFalse(good.get(key))
                    self.assertFalse(good["trade"]["status"].get(key))

        def corrupt_after_dispatch(trade, timeout):
            trade.status.status, trade.status.deals = "Submitted", [{"quantity": "bad"}]
            return trade

        self.api.cancel_order = corrupt_after_dispatch
        result = self.broker.order_cancel({"session_id": self.sid, "order_id": "ab12"})
        self.assertTrue(result["cancel_dispatched"])
        self.assertTrue(result["deal_data_anomaly"])
        self.assertTrue(result["unverified_cancel"])

    def test_r18_averages_keep_full_precision_in_slim_trade_and_cancel_snapshots(self):
        for is_us in (False, True):
            for avg in ("100.00001", "99.99999", "100.00000001"):
                for n in (0, 1, 2):
                    t = fake_trade(deals=[FakeDeal(str(i), D(avg), 1, i) for i in range(n)])
                    t.status.deal_quantity = 2
                    t.status.avg_price = D(avg)
                    w = self.broker._trade_to_wire(t, is_us=is_us)
                    self.assertEqual(w["trade"]["status"]["avg_price"], avg)
                    self.assertEqual(w["status"], "PartFilled")
                    assert_no_floats(self, w)
                for source in (t.order, t):
                    source.avg_price = D("100")
                    w = self.broker._trade_to_wire(t, is_us=is_us)
                    self.assertTrue(w["price_conflict"])
                    self.assertEqual(w["status"], "Unknown")
                    del source.avg_price
        t = fake_trade()
        t.order.account = self.api.stock_account
        t.status.avg_price = D("100.0000")
        self.api.trades = [t]

        def cancel(row, timeout):
            row.status.avg_price = D("100.00004")
            return row

        self.api.cancel_order = cancel
        reply = self.broker.order_cancel({"session_id": self.sid, "order_id": "ab12"})
        self.assertEqual(reply["cancel_evidence"]["trade"]["status"]["avg_price"], "100")
        self.assertEqual(reply["trade"]["status"]["avg_price"], "100.00004")

    def test_r18_partial_requires_real_execution_including_fractional_or_lagging_cumulative(self):
        for is_us in (False, True):
            for token in ("PartFilled", "PartiallyFilled", "Status.Part_Filled"):
                t = fake_trade()
                t.status.status, t.status.deal_quantity = token, 0
                for wrapped in (False, True):
                    if wrapped:
                        t.status.status, t.status.raw_status = "Submitted", token
                    w = self.broker._trade_to_wire(t, is_us=is_us)
                    self.assertEqual(w["status"], "Unknown")
                    self.assertEqual(w["trade"]["status"]["raw_status"], token)
                    self.assertEqual(w["trade"]["status"]["status_detail"], "partial_without_fill")
                    self.assertFalse(w.get("deal_conflict"))
                    self.assertFalse(w.get("unverified_cancel"))
                    self.assertTrue(w["unproven_working"])
                t.status.deal_quantity = -1
                malformed = self.broker._trade_to_wire(t, is_us=is_us)
                self.assertTrue(malformed["deal_conflict"])
                self.assertTrue(malformed["deal_data_anomaly"])
                self.assertFalse(malformed.get("unverified_cancel"))
                t.status.status = token
                for qty in ((1, D("0.5")) if is_us else (1,)):
                    for deals_only in (False, True):
                        t.status.deals = [FakeDeal("A", D("100.00"), qty, 1)] if deals_only else []
                        t.status.deal_quantity = 0 if deals_only else qty
                        w = self.broker._trade_to_wire(t, is_us=is_us)
                        self.assertEqual(w["status"], token)
                        self.assertFalse(w.get("deal_conflict"))
                        self.assertFalse(w.get("unproven_working"))

    def test_r18_order_echo_checks_identity_kind_and_tif_without_inventing_missing_terms(self):
        self.broker.sessions[self.sid].us_account = FakeOrderObj(account_type="H", broker_id="mock", account_id="mock")
        self.api.contracts = types.SimpleNamespace(get=lambda code, **kw: FakeContract(code))
        for is_us in (False, True):
            params = order_params(self.sid, quantity=3)
            if is_us:
                params.update(account="us", code="AAPL", time_in_force="ATC")
                del params["order_lot"], params["order_cond"]
            for state in ("PartFilled", "Rejected"):
                t = fake_trade()
                t.status.status = state
                t.status.deal_quantity = 1 if state == "PartFilled" else 0
                t.contract.code = "aapl" if is_us else "2330.tw"
                t.order.action = "b"
                t.order.price_type = "lmt"
                t.order.time_in_force = "atc" if is_us else "day"
                t.order.order_type = "OrderType.ATC" if is_us else "ROD"
                self.api.place_order = lambda *a, **kw: t
                self.assertEqual(self.broker.order_place(params)["status"], state)
                for obj, key, value in ((t.contract, "code", "OTHER"), (t.order, "action", "Sell"),
                                        (t.order, "quantity", 2), (t.order, "price_type", "MKT"),
                                        (t.order, "order_type", "MKT"), (t.order, "time_in_force", "DAY" if is_us else "IOC"),
                                        (t.order, "tif", "FOK"), (t.order, "price_type", 42)):
                    with self.subTest(is_us=is_us, state=state, key=key):
                        with patch.object(obj, key, value, create=True):
                            w = self.broker.order_place(params)
                            self.assertEqual(w["order_id"], "ab12")
                            self.assertEqual(w["status"], "Unknown")
                            self.assertTrue(w["identity_conflict"])
                            self.assertEqual(w["trade"]["status"]["raw_status"], state)
                del t.order.order_type, t.order.price_type, t.order.time_in_force
                self.assertEqual(self.broker.order_place(params)["status"], state)
                t.order.order_type = "DAY" if is_us else "FOK"
                self.assertEqual(self.broker.order_place(params)["status"], "Unknown")

    def test_r17_cancel_freezes_live_fractional_evidence_before_mutation_or_timeout(self):
        owner = FakeOrderObj(account_type="H", broker_id="mock", account_id="fixture")
        self.broker.sessions[self.sid].us_account = owner
        params = {"session_id": self.sid, "account": "us", "order_id": "ab12"}
        for qty in ("0.5", "1.50000001"):
            for error in (True, False):
                trade = fake_trade(deals=[FakeDeal("d", D("100"), D(qty), 1733272862)])
                trade.order.account = owner
                trade.status.deal_quantity = D(qty)
                trade.status.avg_price = D("100")
                self.api.trades = [trade]

                def cancel(row, timeout):
                    row.status.avg_price = D("99")
                    row.status.deals[0].price = D("99")
                    if error:
                        raise TimeoutError("no response")
                    return row

                self.api.cancel_order = cancel
                if error:
                    with self.assertRaises(sc_mod.RpcError) as ctx:
                        self.broker.order_cancel(params)
                    self.assertTrue(ctx.exception.data["outcome_unknown"])
                    reply = ctx.exception.data["cancel_evidence"]
                else:
                    reply = self.broker.order_cancel(params)
                self.assertEqual(reply["trade"]["status"]["avg_price"], "99")
                original = reply["cancel_evidence"]["trade"]["status"]
                self.assertEqual(original["deal_quantity"], qty)
                self.assertEqual(original["avg_price"], "100")
                self.assertEqual(original["deals"][0]["price"], "100")

    def test_r17_first_fractional_fill_arrives_during_cancel_timeout(self):
        owner = FakeOrderObj(account_type="H", broker_id="mock", account_id="fixture")
        self.broker.sessions[self.sid].us_account = owner
        trade = fake_trade(deals=[])
        trade.order.account = owner
        trade.status.deal_quantity = 0
        self.api.trades = [trade]

        def cancel(row, timeout):
            row.status.deal_quantity = D("0.50000001")
            row.status.avg_price = D("99")
            raise TimeoutError("missing acknowledgement")

        self.api.cancel_order = cancel
        with self.assertRaises(sc_mod.RpcError) as ctx:
            self.broker.order_cancel({"session_id": self.sid, "account": "us", "order_id": "ab12"})
        data = ctx.exception.data
        self.assertTrue(data["outcome_unknown"])
        self.assertEqual(data["cancel_evidence"]["deal_quantity"], "0.50000001")

    def test_r17_same_execution_at_two_prices_stays_quarantined(self):
        trade = fake_trade(deals=[FakeDeal("d", D(p), 1, 1733272862) for p in ("100", "99")])
        reply = self.broker._trade_to_wire(trade, is_us=False)
        self.assertTrue(reply["price_conflict"])
        self.assertTrue(reply["deal_conflict"])
        self.assertEqual(reply["status"], "Unknown")

    def test_cancel_paths(self):
        # This case expects a zero-duration lookup. Real scheduling delays consume the cancel budget.
        with patch.object(sc_mod, "time") as clock:
            clock.monotonic.return_value = 10
            ok = self.broker.order_cancel({"session_id": self.sid, "order_id": "ab12", "timeout_ms": 900})
        self.assertEqual((ok["order_id"], self.api.cancel_calls[0][1]), ("ab12", 900))
        self.assertEqual(ok["trade"]["status"]["deals"][0]["price"], "2255.5")
        self.api.cancel_exc = TimeoutError("cancel timed out")
        with self.assertRaises(sc_mod.RpcError) as ctx:
            self.broker.order_cancel({"session_id": self.sid, "order_id": "ab12"})
        self.assertEqual((ctx.exception.code, ctx.exception.data["retryable"],
                          ctx.exception.data["outcome_unknown"]), (-32005, False, True))
        self.api.cancel_exc, self.api.update_exc = None, ConnectionError("down")
        with self.assertRaises(sc_mod.RpcError) as ctx:  # not in list_trades -> update_status -> dropped link
            self.broker.order_cancel({"session_id": self.sid, "order_id": "zz99"})
        self.assertEqual((ctx.exception.data["retryable"], ctx.exception.data["outcome_unknown"]), (False, False))
        self.assertIs(ctx.exception.data["cancel_dispatched"], False)
        self.assertEqual(len(self.api.cancel_calls), 2)
        self.api.update_exc = None
        with self.assertRaises(sc_mod.RpcError) as ctx:
            self.broker.order_cancel({"session_id": self.sid, "order_id": "zz99"})
        self.assertEqual(ctx.exception.code, -32021)

    def test_read_only_calls_stay_retryable(self):
        self.api.update_exc = TimeoutError("slow")
        with self.assertRaises(sc_mod.RpcError) as ctx:
            self.broker.order_sync({"session_id": self.sid})
        self.assertEqual((ctx.exception.code, ctx.exception.data["retryable"],
                          ctx.exception.data["outcome_unknown"]), (-32005, True, False))
        self.api.update_exc = None
        trades = self.broker.order_sync({"session_id": self.sid})["trades"]
        self.assertEqual(trades[0]["trade"]["status"]["deals"][0]["quantity"], 1)
        assert_no_floats(self, trades)

    def test_m3_p1_2_order_sync_is_slim(self):
        """Only the fields parse_trade consumes travel; never the full Contract (reference, limits, name, ...)."""
        trade = self.broker.order_sync({"session_id": self.sid})["trades"][0]["trade"]
        self.assertEqual(trade["contract"], {"code": "2330", "exchange": "TSE"})
        self.assertEqual((trade["order"]["id"], trade["order"]["action"], trade["order"]["price"],
                          trade["order"]["quantity"], trade["order"]["order_lot"]), ("ab12", "Buy", "2255.5", 3, "Common"))
        self.assertEqual((trade["status"]["status"], trade["status"]["deal_quantity"]), ("PartFilled", 1))
        self.assertEqual(trade["status"]["deals"], [{"seq": "d1", "price": "2255.5", "quantity": 1,
                                                     "ts": 1733272862000000000}])
        full = json.dumps(sc_mod.to_wire(self.api.trades[0]))
        self.assertLess(len(json.dumps(trade)), len(full))
        self.assertNotIn("limit_up", json.dumps(trade))
        # Derived execution evidence is computed from allowlisted deals, never copied from SDK attributes.
        self.assertEqual(set(trade["order"]) - set(sc_mod.TRADE_WIRE_FIELDS["order"]), {"account"})
        self.assertEqual(set(trade["status"]) - set(sc_mod.TRADE_WIRE_FIELDS["status"]),
                         {"deals", "priced_filled_qty", "deal_min_price", "deal_max_price"})

    def test_m3_p1_5_settlements_none_is_json_null(self):
        self.api.settlements = lambda acc: None
        self.assertEqual(self.broker.account_settlements({"session_id": self.sid}), {"settlements": None})
        self.api.settlements = lambda acc: []
        self.assertEqual(self.broker.account_settlements({"session_id": self.sid}), {"settlements": []})

    def test_m3_p1_3_force_relogin_compare_and_swap(self):
        LoginApi.logins = LoginApi.logouts = 0
        self.broker._sj = types.SimpleNamespace(Shioaji=LoginApi)
        p = {"api_key": "K-RELOGIN", "secret_key": "S", "simulation": True}
        a = self.broker.session_open(dict(p))
        b = self.broker.session_open(dict(p))
        self.assertEqual((a["reused"], b["reused"], b["login_id"], LoginApi.logins), (False, True, a["login_id"], 1))
        c = self.broker.session_open(dict(p, force=True, expect_login_id=a["login_id"]))
        self.assertEqual((c["reused"], c["relogin"], LoginApi.logins, LoginApi.logouts), (False, True, 2, 1))
        d = self.broker.session_open(dict(p, force=True, expect_login_id=a["login_id"]))  # stale expectation
        self.assertEqual((d["reused"], d["login_id"], LoginApi.logins), (True, c["login_id"], 2))
        e = self.broker.session_open(dict(p, force=True))  # unconditional
        self.assertEqual((e["relogin"], LoginApi.logins, LoginApi.logouts), (True, 3, 2))
        kinds = [ev["kind"] for m, ev in self.stub.events if m == "evt.session" and ev.get("session_id") == a["session_id"]]
        self.assertEqual(kinds, ["opened", "closed", "relogin", "closed", "relogin"])

    def test_m4_p2_12_positions_unit_is_the_sdk_enum(self):
        """list_positions(unit=...) receives sj.constant.Unit.Share / .Common (the enum object), never "Share"."""
        class Unit(enum.Enum):
            Common = "Common"
            Share = "Share"

        seen = []
        self.api.list_positions = lambda account, unit=None: seen.append(unit) or []
        self.broker._sj = types.SimpleNamespace(constant=types.SimpleNamespace(Unit=Unit))
        self.assertEqual(self.broker.account_positions({"session_id": self.sid, "unit": "Share"}), {"positions": []})
        self.broker.account_positions({"session_id": self.sid})  # default Common
        self.assertIs(seen[0], Unit.Share)
        self.assertIs(seen[1], Unit.Common)
        self.assertNotIsInstance(seen[0], str)
        self.broker._sj = types.SimpleNamespace(Unit=Unit)  # an older SDK exporting Unit at the top level
        self.broker.account_positions({"session_id": self.sid, "unit": "Share"})
        self.assertIs(seen[2], Unit.Share)
        self.assertEqual(sc_mod.sdk_unit(types.SimpleNamespace(), "Share"), "Share")  # no enum at all: last resort

    def test_m4_p2_12_custom_field_only_when_the_order_class_supports_it(self):
        class OldStockOrder:  # an SDK order class WITHOUT custom_field (explicit keyword parameters)
            created = []

            def __init__(self, action=None, price=None, quantity=None, price_type=None, time_in_force=None,
                         order_lot=None, order_cond=None, daytrade_short=None, account=None):
                OldStockOrder.created.append(dict(action=action, price=price))

        class PydanticOrder:  # pydantic v2 shape: the fields are declared in model_fields
            model_fields = {k: None for k in ("action", "price", "quantity", "price_type", "time_in_force",
                                              "order_lot", "order_cond", "daytrade_short", "account",
                                              "custom_field")}
            created = []

            def __init__(self, **kw):
                PydanticOrder.created.append(kw)

        self.assertFalse(sc_mod.accepts_kwarg(OldStockOrder, "custom_field"))
        self.assertTrue(sc_mod.accepts_kwarg(PydanticOrder, "custom_field"))
        self.assertTrue(sc_mod.accepts_kwarg(FakeStockOrder, "custom_field"))  # **kwargs
        self.broker._sj = types.SimpleNamespace(StockOrder=OldStockOrder)
        self.place(custom_field="GT01")  # the old code passed custom_field= and the SDK raised TypeError
        self.assertEqual(len(OldStockOrder.created), 1)
        self.broker._sj = types.SimpleNamespace(StockOrder=PydanticOrder)
        self.place(custom_field="GT01")
        self.place()
        self.assertEqual(PydanticOrder.created[0]["custom_field"], "GT01")
        self.assertNotIn("custom_field", PydanticOrder.created[1])  # None is never sent

    def test_shioaji_180_us_order_rejects_custom_field(self):
        # Real Shioaji 1.8.0 StockOrder raises ValueError if custom_field is passed on US IntlAccount orders
        with self.assertRaises(sc_mod.RpcError) as ctx:
            sc_mod.validate_us_order_params({
                "session_id": "s" * 64,
                "code": "SMH",
                "action": "Buy",
                "price": "250.00",
                "quantity": 1,
                "price_type": "LMT",
                "time_in_force": "DAY",
                "custom_field": "GT01",
            })
        self.assertEqual(ctx.exception.code, sc_mod.INVALID_PARAMS)
        p = sc_mod.validate_us_order_params({
            "session_id": "s" * 64,
            "code": "SMH",
            "action": "Buy",
            "price": "250.00",
            "quantity": 1,
            "price_type": "LMT",
            "time_in_force": "DAY",
        })
        self.assertIsNone(p["custom_field"])

    def test_shioaji_180_pyo3_virtual_str_enum_is_json_serializable(self):
        # Shioaji 1.8.0 PyO3 enums (AccountType, Currency, TickType, Action) report isinstance(x, str)==True
        # via __class__ while NOT inheriting CPython str (json.dumps raises TypeError if returned raw!).
        class _FakePyO3Enum:
            def __init__(self, val):
                self._val = val

            @property
            def value(self):
                return self._val

            @property
            def __class__(self):
                return str

        e = _FakePyO3Enum("USD")
        self.assertTrue(isinstance(e, str))
        with self.assertRaises(TypeError):
            json.dumps(e)
        w = sc_mod.to_wire({"currency": e, "list": [e]})
        self.assertEqual(w, {"currency": "USD", "list": ["USD"]})
        self.assertIs(type(w["currency"]), str)
        self.assertEqual(json.dumps(w), '{"currency": "USD", "list": ["USD"]}')

    def test_m4_p1_2_session_events_carry_their_login_generation(self):
        api_old, api_new = CallbackApi(), CallbackApi()
        old = sc_mod._Session("s" * 64, api_old, True, [], login_id=3)
        self.broker._register_callbacks(old)
        new = sc_mod._Session("s" * 64, api_new, True, [], login_id=4)
        self.broker._register_callbacks(new)
        api_old.callbacks["set_session_down_callback"]()  # the dead login's SDK object fires late
        api_new.callbacks["set_event_callback"](0, 13, "Reconnecting", "ok")
        evs = [ev for m, ev in self.stub.events if m == "evt.session"]
        self.assertEqual([(e["kind"], e["login_id"]) for e in evs], [("session_down", 3), ("sdk_event", 4)])

    def test_quote_subscribe_uses_sdk_enum_and_us_tick_exception_safe(self):
        class QuoteType(enum.Enum):
            Tick = "tick"
            BidAsk = "bidask"

        seen = []
        self.api.subscribe = lambda contract, **kw: seen.append(kw)
        self.api.contracts = types.SimpleNamespace(get=lambda code, region="TW", **_kw: {"code": code, "region": region})
        self.broker._sj = types.SimpleNamespace(QuoteType=QuoteType, QuoteVersion=types.SimpleNamespace(v1="v1"))
        self.broker.quote_subscribe({"session_id": self.sid, "code": "SMH", "region": "US", "quote_type": "tick"})
        self.broker.quote_subscribe({"session_id": self.sid, "code": "2330", "region": "TW", "quote_type": "bidask"})
        self.assertIs(seen[0]["quote_type"], QuoteType.Tick)
        self.assertIs(seen[1]["quote_type"], QuoteType.BidAsk)

        api = CallbackApi()
        api.set_on_tick_stk_us_v1_callback = lambda cb: api.callbacks.__setitem__("us_tick", cb)
        sess = sc_mod._Session("s" * 64, api, True, [], us_account={"account_id": "H1"}, login_id=5)
        self.broker._register_callbacks(sess)

        class _ExplodingTick:
            code = "SMH"
            def to_dict(self):
                raise RuntimeError("boom")
            def __getattr__(self, name):
                if name in ("isoformat", "keys", "value", "model_dump", "dict"):
                    return None
                raise RuntimeError("boom")

        # Must catch & count as invalid rather than letting an exception escape into the SDK callback thread
        before_invalid = len(self.stub.invalid)
        api.callbacks["us_tick"]()  # IndexError on empty args -> caught cleanly
        self.assertEqual(len(self.stub.invalid), before_invalid + 1)

    def test_r9_06_cancel_disambiguation_timezone_single_candidate_and_lot(self):
        """R9-06: US Taipei-vs-NY cross-day timezone conversion, single-candidate contradiction rejection, and exact TW lot scaling."""
        # 1. Cross-day US timezone: old order is Taipei D 02:00+08:00 (= NY D-1 13:00-05:00),
        #    new order is Taipei D+1 02:00+08:00 (= NY D 13:00-05:00). Requesting NY date D MUST select new order only!
        us_acct = FakeOrderObj(account_type="H", broker_id="9A95", account_id="H-1")
        tr_old = FakeOrderObj(
            contract=FakeOrderObj(code="NVDA", exchange="NASDAQ"),
            order=FakeOrderObj(id="REC-US", action="Buy", quantity=10, account=us_acct),
            status=FakeOrderObj(status="Filled", order_datetime="2026-12-15 02:00:00+08:00"),
            tag="old_ny_d_minus_1",
        )
        tr_new = FakeOrderObj(
            contract=FakeOrderObj(code="NVDA", exchange="NASDAQ"),
            order=FakeOrderObj(id="REC-US", action="Buy", quantity=10, account=us_acct),
            status=FakeOrderObj(status="Submitted", order_datetime="2026-12-16 02:00:00+08:00"),
            tag="new_ny_d",
        )
        self.api.trades = [tr_old, tr_new]
        sess = self.broker._session({"session_id": self.sid})
        picked = self.broker._find_trade(
            sess, "REC-US", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_acct,
            expected={"symbol": "NVDA", "action": "Buy", "quantity": 10, "order_date": "2026-12-15"},
            final_check=True,
        )
        self.assertIs(picked, tr_new)

        # 2. Single-candidate contradiction (stale cache only has old NY D-1 trade, or wrong symbol/lot): MUST NOT cancel!
        self.api.trades = [tr_old]
        self.assertIsNone(self.broker._find_trade(
            sess, "REC-US", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_acct,
            expected={"symbol": "NVDA", "action": "Buy", "quantity": 10, "order_date": "2026-12-15"},
            final_check=False,
        ))
        with self.assertRaises(sc_mod.RpcError) as ctx_old:
            self.broker._find_trade(
                sess, "REC-US", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_acct,
                expected={"symbol": "NVDA", "action": "Buy", "quantity": 10, "order_date": "2026-12-15"},
                final_check=True,
            )
        self.assertTrue(ctx_old.exception.data.get("ambiguous"))

        # 3. Exact TW lot scaling: Common qty=1 (=1000 shares) MUST reject odd-lot hint quantity=1, and accept quantity=1000!
        tw_acct = FakeOrderObj(account_type="S", broker_id="9A95", account_id="S-1")
        tr_common = FakeOrderObj(
            contract=FakeOrderObj(code="2330", exchange="TSE"),
            order=FakeOrderObj(id="TW-LOT", action="Buy", quantity=1, order_lot="Common", account=tw_acct),
            status=FakeOrderObj(status="Submitted", order_datetime="2026-12-15 09:30:00"),
        )
        self.api.trades = [tr_common]
        with self.assertRaises(sc_mod.RpcError) as ctx_lot:
            self.broker._find_trade(
                sess, "TW-LOT", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
                expected={"symbol": "2330", "action": "Buy", "quantity": 1, "order_date": "2026-12-15"},
                final_check=True,
            )
        self.assertTrue(ctx_lot.exception.data.get("ambiguous"))
        self.assertIs(self.broker._find_trade(
            sess, "TW-LOT", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
            expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
            final_check=True,
        ), tr_common)

    def test_r10_09_ag_r10_p1_1_decimal_qty_string_qty_action_alias_enum_and_zero_price_unseq(self):
        """AG-R10-P1-1 + R10-09: Decimal US qty, string TW qty, B/S action aliases, Enum AccountType, trade_date fallback & zero-price unseq."""
        from decimal import Decimal
        import enum

        class FakeAcctType(enum.Enum):
            Intl = "H"
            Stock = "S"

        class FakeOrderObj:
            def __init__(self, **kw):
                for k, v in kw.items():
                    setattr(self, k, v)

        sess = self.broker._session({"session_id": self.sid})

        # 1. AG-R10-P1-1 (P1): Shioaji 1.8.1 US OrderResult.quantity is Decimal! Mismatch Decimal("100") vs 5 MUST reject!
        us_enum_acct = FakeOrderObj(account_type=FakeAcctType.Intl, broker_id="9A95", account_id="H-1")
        tr_us_wrong = FakeOrderObj(
            contract=FakeOrderObj(code="NVDA", exchange="NASDAQ"),
            order=FakeOrderObj(id="U-DEC", action="B", quantity=Decimal("100"), trade_date="20261214", account=us_enum_acct),
            status=FakeOrderObj(status="Submitted", order_datetime=None),
        )
        self.api.trades = [tr_us_wrong]
        with self.assertRaises(sc_mod.RpcError) as ctx_dec:
            self.broker._find_trade(
                sess, "U-DEC", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_enum_acct,
                expected={"symbol": "NVDA", "action": "Buy", "quantity": 5, "order_date": "2026-12-14"},
                final_check=True, is_us=True,
            )
        self.assertTrue(ctx_dec.exception.data.get("ambiguous"))
        # Matching Decimal("100") + action alias "B" + Enum AccountType + order.trade_date fallback "20261214" MUST succeed!
        self.assertIs(self.broker._find_trade(
            sess, "U-DEC", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_enum_acct,
            expected={"symbol": "NVDA", "action": "Buy", "quantity": 100, "order_date": "2026-12-14"},
            final_check=True, is_us=True,
        ), tr_us_wrong)
        # Wrong date against order.trade_date fallback MUST reject!
        with self.assertRaises(sc_mod.RpcError) as ctx_td:
            self.broker._find_trade(
                sess, "U-DEC", lambda fn, *a, **kw: fn(*a, **kw), want_acct=us_enum_acct,
                expected={"symbol": "NVDA", "action": "Buy", "quantity": 100, "order_date": "2026-12-15"},
                final_check=True, is_us=True,
            )
        self.assertTrue(ctx_td.exception.data.get("ambiguous"))

        # 2. R10-09: TW string quantity "2" on Common (=2000 shares) MUST reject expected 1000, accept 2000; garbage qty rejects!
        tw_enum_acct = FakeOrderObj(account_type=FakeAcctType.Stock, broker_id="9A95", account_id="S-1")
        tr_tw_str = FakeOrderObj(
            contract=FakeOrderObj(code="2330", exchange="TSE"),
            order=FakeOrderObj(id="TW-STR", action="S", quantity="2", order_lot="Common", account=tw_enum_acct),
            status=FakeOrderObj(status="Submitted", order_datetime="2026-12-15 09:30:00"),
        )
        self.api.trades = [tr_tw_str]
        with self.assertRaises(sc_mod.RpcError) as ctx_s1:
            self.broker._find_trade(
                sess, "TW-STR", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_enum_acct,
                expected={"symbol": "2330", "action": "Sell", "quantity": 1000, "order_date": "2026-12-15"},
                final_check=True, is_us=False,
            )
        self.assertTrue(ctx_s1.exception.data.get("ambiguous"))
        self.assertIs(self.broker._find_trade(
            sess, "TW-STR", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_enum_acct,
            expected={"symbol": "2330", "action": "Sell", "quantity": 2000, "order_date": "2026-12-15"},
            final_check=True, is_us=False,
        ), tr_tw_str)

        # 3. _enforce_cancel_evidence_on_wire: null deal_quantity + unsequenced zero-price backfill [5@0, 5@100] -> quarantine!
        wire_dup = {
            "order_id": "Z1",
            "status": "Cancelled",
            "deal_quantity": None,
            "cancel_quantity": 0,
            "trade": {
                "order": {"id": "Z1", "quantity": 10},
                "status": {
                    "status": "Cancelled",
                    "deal_quantity": None,
                    "cancel_quantity": 0,
                    "deals": [
                        {"seq": "", "quantity": 5, "price": 0, "ts": 1000},
                        {"seq": "", "quantity": 5, "price": 100, "ts": 1000},
                    ],
                },
            },
        }
        out = sc_mod.ShioajiBroker._enforce_cancel_evidence_on_wire(wire_dup, True)
        self.assertTrue(out.get("unverified_cancel"))
        self.assertEqual(out.get("status"), "Unknown")

    def test_r11_wave13_acct_type_tw_fallback_date_undated_and_explicit_dq_deals(self):
        """R11-07 + R11-10 + R11-11 + NEW-R11-P2-3 + NEW-R11-P3-3: raw INTL/STOCK canonicalization, TW fallback trade_date,
        undated rejection on final_check=False & multi-candidate ambiguity, and explicit deal_quantity + mixed-unit deals[]!"""
        class FakeObj:
            def __init__(self, **kw):
                for k, v in kw.items():
                    setattr(self, k, v)

        sess = self.broker._session({"session_id": self.sid})

        # 1. R11-10: raw INTL/SUBBROKERAGE/US -> "H" and STOCK/TW -> "S" in BOTH trade_to_slim_wire & _trade_to_wire!
        for raw_at, want_at in [("INTL", "H"), ("SUBBROKERAGE", "H"), ("US", "H"), ("STOCK", "S"), ("TW", "S")]:
            tr = FakeObj(
                contract=FakeObj(code="NVDA" if want_at == "H" else "2330", exchange="NASDAQ" if want_at == "H" else "TSE"),
                order=FakeObj(
                    id="AT-1", action="Buy", quantity=10, price=100,
                    account=FakeObj(account_type=raw_at, broker_id="9A95", account_id="A1"),
                ),
                status=FakeObj(status="Submitted", order_datetime="2026-12-15 09:30:00", deal_quantity=0, cancel_quantity=0),
            )
            slim = sc_mod.trade_to_slim_wire(tr)
            full = self.broker._trade_to_wire(tr, is_us=(want_at == "H"))
            self.assertEqual(slim["order"]["account"]["account_type"], want_at)
            self.assertEqual(full["trade"]["order"]["account"]["account_type"], want_at)
            self.assertEqual(sc_mod._canonical_acct_type(tr.order.account), want_at)

        # 2. R11-07 + NEW-R11-P2-3: TW fallback-only order.trade_date (with order_datetime=None) matches right day & rejects wrong day!
        tw_acct = FakeObj(account_type="STOCK", broker_id="9A95", account_id="S-1")
        tr_tw_td = FakeObj(
            contract=FakeObj(code="2330", exchange="TSE"),
            order=FakeObj(id="TW-TD", action="Buy", quantity=1, order_lot="Common", trade_date="20261215", account=tw_acct),
            status=FakeObj(status="Submitted", order_datetime=None),
        )
        self.api.trades = [tr_tw_td]
        self.assertIs(self.broker._find_trade(
            sess, "TW-TD", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
            expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
            final_check=False, is_us=False,
        ), tr_tw_td)
        with self.assertRaises(sc_mod.RpcError) as ctx_tw_wrong:
            self.broker._find_trade(
                sess, "TW-TD", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
                expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-14"},
                final_check=True, is_us=False,
            )
        self.assertTrue(ctx_tw_wrong.exception.data.get("ambiguous"))

        # 3. R11-07: undated candidate MUST be rejected on final_check=False AND fail closed as ambiguous when paired with dated match!
        tr_undated = FakeObj(
            contract=FakeObj(code="2330", exchange="TSE"),
            order=FakeObj(id="TW-UND", action="Buy", quantity=1, order_lot="Common", account=tw_acct),
            status=FakeObj(status="Submitted", order_datetime=None),
        )
        self.api.trades = [tr_undated]
        self.assertIsNone(self.broker._find_trade(
            sess, "TW-UND", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
            expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
            final_check=False, is_us=False,
        ))
        tr_dated = FakeObj(
            contract=FakeObj(code="2330", exchange="TSE"),
            order=FakeObj(id="TW-UND", action="Buy", quantity=1, order_lot="Common", trade_date="20261215", account=tw_acct),
            status=FakeObj(status="Submitted", order_datetime="2026-12-15 09:30:00"),
        )
        self.api.trades = [tr_dated, tr_undated]
        with self.assertRaises(sc_mod.RpcError) as ctx_amb:
            self.broker._find_trade(
                sess, "TW-UND", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
                expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
                final_check=True, is_us=False,
            )
        self.assertTrue(ctx_amb.exception.data.get("ambiguous"))

        # 4. R11-11 + NEW-R11-P3-3: explicit lagging deal_quantity=5 + mixed sec/ms deals [5@100, 5@100] -> quarantine!
        wire_lag = {
            "order_id": "Z-LAG",
            "status": "Cancelled",
            "deal_quantity": 5,
            "cancel_quantity": 5,
            "trade": {
                "order": {"id": "Z-LAG", "quantity": 10},
                "status": {
                    "status": "Cancelled",
                    "deal_quantity": 5,
                    "cancel_quantity": 5,
                    "deals": [
                        {"seq": "", "quantity": 5, "price": 100, "ts": 1700000000},
                        {"seq": "", "quantity": 5, "price": 100, "ts": 1700000000000},
                    ],
                },
            },
        }
        out_lag = sc_mod.ShioajiBroker._enforce_cancel_evidence_on_wire(wire_lag, True)
        self.assertTrue(out_lag.get("unverified_cancel"))
        self.assertEqual(out_lag.get("status"), "Unknown")
        # 5. R11-11: null deal_quantity + zero-price backfill [5@0, 5@100] with sec vs ms ts -> quarantine!
        #    AND explicit lagging deal_quantity=5 + distinct sequenced deals [5@100 seq="1", 5@101 seq="2"] + cancel_qty=5 -> quarantine!
        wire_zp = {
            "order_id": "Z-ZP",
            "status": "Cancelled",
            "deal_quantity": None,
            "cancel_quantity": 0,
            "trade": {
                "order": {"id": "Z-ZP", "quantity": 10},
                "status": {
                    "status": "Cancelled",
                    "deal_quantity": None,
                    "cancel_quantity": 0,
                    "deals": [
                        {"seq": "", "quantity": 5, "price": 0, "ts": 1700000000},
                        {"seq": "", "quantity": 5, "price": 100, "ts": 1700000000000},
                    ],
                },
            },
        }
        out_zp = sc_mod.ShioajiBroker._enforce_cancel_evidence_on_wire(wire_zp, True)
        self.assertTrue(out_zp.get("unverified_cancel"))
        self.assertEqual(out_zp.get("status"), "Unknown")
        wire_seq_lag = {
            "order_id": "Z-SLAG",
            "status": "Cancelled",
            "deal_quantity": 5,
            "cancel_quantity": 5,
            "trade": {
                "order": {"id": "Z-SLAG", "quantity": 10},
                "status": {
                    "status": "Cancelled",
                    "deal_quantity": 5,
                    "cancel_quantity": 5,
                    "deals": [
                        {"seq": "1", "quantity": 5, "price": 100, "ts": 1700000000},
                        {"seq": "2", "quantity": 5, "price": 101, "ts": 1700000001},
                    ],
                },
            },
        }
        out_slag = sc_mod.ShioajiBroker._enforce_cancel_evidence_on_wire(wire_seq_lag, True)
        self.assertTrue(out_slag.get("unverified_cancel"))
        self.assertEqual(out_slag.get("status"), "Unknown")

    def test_r12_wave14_undated_singleton_date_conflict_us_alias_and_malformed_deals(self):
        """R12-04 + R12-08 + R12-22: undated singleton fails closed even on final_check=True, order_datetime vs
        order.trade_date disagreement fails closed, invalid civil dates rejected, find_us_account aliases, malformed deals preserved."""
        class FakeObj:
            def __init__(self, **kw):
                for k, v in kw.items():
                    setattr(self, k, v)

        sess = self.broker._session({"session_id": self.sid})
        tw_acct = FakeObj(account_type="STOCK", broker_id="9A95", account_id="S-1")

        # 1. R12-04 + R12-22: undated singleton MUST raise ambiguous RpcError even on final_check=True when exp_dates supplied!
        tr_und = FakeObj(
            contract=FakeObj(code="2330", exchange="TSE"),
            order=FakeObj(id="TW-UND-F", action="Buy", quantity=1, order_lot="Common", account=tw_acct),
            status=FakeObj(status="Submitted", order_datetime=None),
        )
        self.api.trades = [tr_und]
        with self.assertRaises(sc_mod.RpcError) as ctx_und:
            self.broker._find_trade(
                sess, "TW-UND-F", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
                expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
                final_check=True, is_us=False,
            )
        self.assertTrue(ctx_und.exception.data.get("ambiguous"))

        # 2. R12-04 + R12-22: populated order_datetime (2026-12-14) vs order.trade_date (20261215) disagreement -> ambiguous!
        tr_disc = FakeObj(
            contract=FakeObj(code="2330", exchange="TSE"),
            order=FakeObj(id="TW-DISC", action="Buy", quantity=1, order_lot="Common", trade_date="20261215", account=tw_acct),
            status=FakeObj(status="Submitted", order_datetime="2026-12-14 09:30:00"),
        )
        self.api.trades = [tr_disc]
        with self.assertRaises(sc_mod.RpcError) as ctx_disc:
            self.broker._find_trade(
                sess, "TW-DISC", lambda fn, *a, **kw: fn(*a, **kw), want_acct=tw_acct,
                expected={"symbol": "2330", "action": "Buy", "quantity": 1000, "order_date": "2026-12-15"},
                final_check=True, is_us=False,
            )
        self.assertTrue(ctx_disc.exception.data.get("ambiguous"))

        # 3. R12-04: invalid civil date (2026-02-30) rejected by both date normalizers!
        self.assertEqual(sc_mod.ShioajiBroker._exchange_date_str("2026-02-30 09:30:00", False), "")
        self.assertEqual(sc_mod.ShioajiBroker._norm_trade_date_fallback("20260230"), "")
        self.assertEqual(sc_mod.ShioajiBroker._norm_trade_date_fallback("2026-02-28"), "2026-02-28")

        # 4. R12-08: find_us_account recognizes INTL / SUBBROKERAGE / US canonical aliases!
        for raw_at in ("INTL", "SUBBROKERAGE", "US", "AccountType.H"):
            accts = [FakeObj(account_type=raw_at, broker_id="9A95", account_id="H-ALIAS")]
            got_us = sc_mod.find_us_account(FakeObj(), accts)
            self.assertIsNotNone(got_us)
            self.assertEqual(got_us.account_id, "H-ALIAS")

        # 5. R12-22: malformed non-iterable deals=123 & dict deals={"bad":1} preserved in wire & quarantined!
        for bad_deals in (123, {"bad": 1}):
            tr_bad = FakeObj(
                contract=FakeObj(code="NVDA", exchange="NASDAQ"),
                order=FakeObj(id="US-BD", action="Buy", quantity=10, price=100,
                              account=FakeObj(account_type="H", broker_id="9A95", account_id="H1")),
                status=FakeObj(status="Cancelled", order_datetime="2026-12-15 10:00:00",
                               deal_quantity=0, cancel_quantity=10, deals=bad_deals),
            )
            slim = sc_mod.trade_to_slim_wire(tr_bad)
            self.assertNotIsInstance(slim["status"]["deals"], list)
            full = self.broker._trade_to_wire(tr_bad, is_us=True)
            self.assertTrue(full.get("unverified_cancel"))
            self.assertEqual(full.get("status"), "Unknown")

    def test_r15_cancel_requires_proven_account_lot_and_consistent_dates_without_hints(self):
        params = {"session_id": self.sid, "order_id": "ab12"}
        epoch = int(datetime.datetime(2026, 12, 4, 1, 1, 2, tzinfo=datetime.timezone.utc).timestamp())

        def candidate():
            tr = fake_trade()
            tr.order.account = FakeOrderObj(account_type="AccountType.S", broker_id="9A95", account_id="0000001")
            tr.order.trade_date = "20261204"
            tr.status.canonical_trade_date = "2026-12-04"
            tr.status.order_ts = epoch
            self.api.trades = [tr]
            return tr

        candidate()
        self.assertTrue(self.broker.order_cancel(params)["cancel_dispatched"])
        for obj, field, bad in (
                ("order", "trade_date", "20261205"), ("order", "trade_date", "20260229"),
                ("status", "order_datetime", "2026-12-04 09:01:02+08:00junk"),
                ("status", "order_ts", epoch + 86400), ("status", "order_ts", "bad"),
                ("status", "canonical_trade_date", "2026-02-30"),
                ("status", "canonical_trade_date", "2026-12-05"),
                ("order", "account", None), ("account", "broker_id", ""), ("account", "broker_id", "other"),
                ("account", "account_id", None), ("account", "account_type", "US"),
                ("order", "order_lot", "NotOdd"), ("order", "order_lot", "CommonExtra"),
                ("order", "order_lot", "Unknown.Odd")):
            with self.subTest(obj=obj, field=field, value=bad):
                tr = candidate()
                setattr(tr.order.account if obj == "account" else getattr(tr, obj), field, bad)
                with self.assertRaises(sc_mod.RpcError) as error:
                    self.broker.order_cancel(params)
                self.assertTrue(error.exception.data["ambiguous"])
                self.assertIs(error.exception.data["cancel_dispatched"], False)
                self.assertIs(error.exception.data["outcome_unknown"], False)
                self.assertEqual(len(self.api.cancel_calls), 1)
        for lot, shares in (("Odd", 3), ("IntradayOdd", 3), ("StockOrderLot.Odd", 3),
                            ("Common", 3000), ("Fixing", 3000), ("BlockTrade", 3000)):
            candidate().order.order_lot = lot
            self.assertTrue(self.broker.order_cancel(dict(params, quantity=shares))["cancel_dispatched"])

    def test_r15_sync_isolates_broken_order_and_preserves_partial_iterator(self):
        class BrokenStatus:
            @property
            def status(self):
                raise ValueError("broken SDK field")

        good = self.api.trades[0]
        broken = fake_trade("bad")
        broken.status = BrokenStatus()
        self.api.trades = [broken, good]
        p = {"session_id": self.sid}
        wire = self.broker.order_sync(p)
        self.assertFalse(wire.get("has_incomplete_batch", False))
        self.assertEqual(wire["trades"][0], {"order_id": "bad", "identity_conflict": True})
        self.assertEqual(wire["trades"][1]["order_id"], "ab12")
        self.assertTrue(self.broker.order_cancel(dict(p, order_id="ab12"))["cancel_dispatched"])

        def interrupted():
            yield good
            raise RuntimeError("truncated batch")

        self.api.list_trades = interrupted
        partial = self.broker.order_sync(p)
        self.assertTrue(partial["has_incomplete_batch"])
        self.assertEqual([w["order_id"] for w in partial["trades"]], ["ab12"])

    def test_r15_cancel_distinguishes_preflight_timeout_and_post_dispatch_conversion(self):
        p = {"session_id": self.sid, "order_id": "ab12"}
        def timeout():
            raise TimeoutError("list_trades timed out")

        self.api.list_trades = timeout
        with self.assertRaises(sc_mod.RpcError) as err:
            self.broker.order_cancel(p)
        self.assertIs(err.exception.data["cancel_dispatched"], False)
        self.assertIs(err.exception.data["outcome_unknown"], False)
        self.assertFalse(self.api.cancel_calls)
        self.api.list_trades = lambda: self.api.trades
        self.api.cancel_exc = TimeoutError("no reply")
        with self.assertRaises(sc_mod.RpcError) as err:
            self.broker.order_cancel(p)
        self.assertTrue(err.exception.data["outcome_unknown"])
        self.assertNotIn("cancel_dispatched", err.exception.data)
        self.api.cancel_exc = None
        def broken_response(*args, **kwargs):
            raise ValueError("invalid response")

        self.broker._trade_to_wire = broken_response
        with self.assertRaises(sc_mod.RpcError) as err:
            self.broker.order_cancel(p)
        self.assertIs(err.exception.data["cancel_dispatched"], True)
        self.assertTrue(err.exception.data["outcome_unknown"])
        self.assertEqual(len(self.api.cancel_calls), 2)

    def test_r15_alias_discovery_positions_balance_and_wrong_market(self):
        for kind, want, aliases in (("stock", "S", ("STOCK", "TW", "S", "AccountType.S")),
                                    ("us", "H", ("INTL", "SUBBROKERAGE", "US", "H", "AccountType.H"))):
            for alias in aliases:
                with self.subTest(alias=alias):
                    acc = FakeOrderObj(account_type=alias, broker_id="9A95", account_id="A1")
                    other = FakeOrderObj(account_type="H" if want == "S" else "S")
                    self.api.stock_account = self.api.us_account = other
                    sess = sc_mod._Session(self.sid, self.api, True, [other, acc])
                    self.broker.sessions[self.sid] = sess
                    self.assertIs(self.broker._account(sess, kind), acc)
                    self.api.list_positions = lambda account, **kw: [{"account_type": account.account_type}]
                    self.api.account_balance = lambda account, **kw: {"account_type": account.account_type}
                    p = {"session_id": self.sid, "account": kind}
                    self.assertEqual(self.broker.account_positions(p)["positions"][0]["account_type"], want)
                    self.assertEqual(self.broker.account_balance(p)["balance"]["account_type"], want)
                    self.api.list_positions = lambda account, **kw: [other]
                    self.api.account_balance = lambda account, **kw: other
                    with self.assertRaises(sc_mod.RpcError):
                        self.broker.account_positions(p)
                    with self.assertRaises(sc_mod.RpcError):
                        self.broker.account_balance(p)

    def test_r15_place_malformed_deals_never_close_or_release(self):
        for status in ("Cancelled", "Failed", "Rejected", "Expired", "Filled"):
            trade = fake_trade()
            trade.status.status = status
            trade.status.deal_quantity = 0
            trade.status.cancel_quantity = 3
            self.api.place_order = lambda *a, **kw: trade
            for malformed in (123, {"quantity": 3}, "bad", set(), [None], [{"quantity": -1}]):
                with self.subTest(status=status, deals=malformed):
                    trade.status.deals = malformed
                    wire = self.place(quantity=3)
                    self.assertEqual(wire["status"], "Unknown")
                    self.assertEqual(wire["trade"]["status"]["status"], "Unknown")
                    self.assertTrue(wire["unverified_cancel"])
            if status in ("Failed", "Rejected"):
                trade.status.deals = [{"quantity": 3, "seq": "A"}]
                self.assertEqual(self.place(quantity=3)["status"], "Unknown")
                for clean in ([], None):
                    trade.status.deals = clean
                    self.assertEqual(self.place(quantity=3)["status"], status)


    def test_wave16_deals_view_is_validated_like_a_list(self):
        for state, filled, cancelled in (("Filled", 3, 0), ("Cancelled", 0, 3)):
            for seq in (list, tuple, DealsView):
                with self.subTest(state=state, seq=seq):
                    t = fake_trade()
                    t.status.status = state
                    t.status.deal_quantity = filled
                    t.status.cancel_quantity = cancelled
                    t.status.deals = seq([FakeDeal("one", D("2255.50"), 3, 17)] if filled else [])
                    wire = self.broker._trade_to_wire(t, is_us=False)
                    self.assertEqual(wire["status"], state)
                    self.assertNotIn("unverified_cancel", wire)
                    items = wire["trade"]["status"]["deals"]
                    self.assertIsInstance(items, list)
                    self.assertEqual(len(items), int(bool(filled)))
                    if filled:
                        self.assertEqual(items[0]["price"], "2255.5")
        for bad in (None, 123, {}, {"quantity": 0}, {"quantity": 1, "price": D("NaN")},
                    {"seq": "one", "quantity": 1, "price": None, "invalid_numeric_fields": True}):
            t = fake_trade(deals=[bad])
            w = self.broker._trade_to_wire(t, is_us=False)
            self.assertEqual(w["status"], "Unknown")
            self.assertTrue(w["trade"]["status"]["malformed_deals"])

    def test_wave16_malformed_shape_and_nonfinite_order_fields_cannot_prove_rejection(self):
        for field in ("order", "contract", "status"):
            t = fake_trade()
            t.status.status = "Failed"
            t.status.deal_quantity = 0
            setattr(t, field, 123)
            self.api.place_order = lambda *a, **kw: t
            self.assertEqual(self.place()["status"], "Unknown")
        for raw in (float("nan"), float("inf"), float("-inf"), D("NaN"), D("Infinity"), D("-Infinity")):
            for field in ("deal_quantity", "cancel_quantity", "order_quantity", "price", "quantity", "avg_price"):
                with self.subTest(raw=raw, field=field):
                    t = fake_trade()
                    t.status.status = "Rejected"
                    t.status.deal_quantity = 0
                    setattr(t.order if field in ("quantity", "price") else t.status, field, raw)
                    self.api.place_order = lambda *a, **kw: t
                    w = self.place()
                    self.assertEqual(w["status"], "Unknown")
                    self.assertTrue(w["trade"]["status"]["invalid_numeric_fields"])
                    self.assertTrue(w["deal_conflict"])
                    json.dumps(w, allow_nan=False)

    def test_wave16_all_states_conserve_quantities(self):
        for state in ("Submitted", "PartiallyFilled", "Cancelled", "Filled", "Rejected"):
            for d, c in ((0, 4), (2, 2), (4, 0), (0, -1)):
                with self.subTest(state=state, d=d, c=c):
                    t = fake_trade()
                    t.status.status, t.status.deal_quantity, t.status.cancel_quantity = state, d, c
                    w = self.broker._trade_to_wire(t, is_us=False)
                    self.assertTrue(w["deal_conflict"])
                    self.assertEqual(w["trade"]["status"]["raw_status"], state)
                    self.assertEqual(w["status"], "Unknown")
        t = fake_trade()
        t.status.status, t.status.deals = "Submitted", 123
        w = self.broker._trade_to_wire(t, is_us=False)
        self.assertTrue(w["trade"]["status"]["malformed_deals"])
        self.assertEqual(w["status"], "Unknown")

    def test_wave16_first_contract_expiry_stops_tw_fallback_and_snapshot_skipping(self):
        sess = self.broker.sessions[self.sid]
        for exc in (RuntimeError("Token is expired"), RuntimeError("HTTP 401"), HttpError("expired", 401),
                    RuntimeError("401 Unauthorized"), RuntimeError("401 Client Error: Unauthorized"),
                    RuntimeError("SessionNotEstablished"), type("AuthError", (Exception,), {})("down"),
                    type("TokenError", (Exception,), {})("expired")):
            calls = []
            def dead(*a, **kwargs):
                calls.append(1)
                raise exc

            class Stocks:
                __getitem__ = dead

            self.api.contracts = types.SimpleNamespace(get=dead)
            for region, stocks in (("US", None), ("TW", Stocks()), ("TW", None)):
                calls.clear()
                self.api.Contracts.Stocks = stocks
                with self.assertRaises(sc_mod.RpcError) as err:
                    self.broker._contract(sess, "TEST", region)
                self.assertEqual(len(calls), 1)
                self.assertTrue(err.exception.data["session_invalid"])
                self.assertEqual(err.exception.data["status_code"], 401)
                self.assertFalse(err.exception.data["outcome_unknown"])
                with self.assertRaises(sc_mod.RpcError) as error:
                    self.broker.quote_snapshots(dict(session_id=self.sid, region=region, skip_missing=True, codes=["TEST"]))
                self.assertTrue(error.exception.data["session_invalid"])

    def test_wave16_dead_session_iterator_and_missing_inventory_are_not_empty_successes(self):
        p = {"session_id": self.sid}
        def expired(*args, **kwargs):
            yield self.api.trades[0]
            raise ConnectionError("SessionNotEstablished")

        self.api.list_trades = self.api.settlements = self.api.list_positions = expired
        for query in (self.broker.order_sync, self.broker.account_settlements, self.broker.account_positions):
            with self.assertRaises(sc_mod.RpcError) as error:
                query(p)
            self.assertTrue(error.exception.data["session_invalid"])
        self.api.list_positions = lambda *a, **kw: None
        with self.assertRaises(sc_mod.RpcError):
            self.broker.account_positions(p)
        self.api.list_positions = lambda *a, **kw: []
        self.assertEqual(self.broker.account_positions(p), {"positions": []})

    def test_wave16_session_signal_survives_sdk_queries_and_mutations(self):
        token_error = type("TokenError", (Exception,), {"__module__": "shioaji.error"})
        def expired(*a, **kw):
            raise token_error("expired")

        for method, sdk, args, mutation in (
                ("account_positions", "list_positions", {}, False),
                ("account_balance", "account_balance", {}, False),
                ("account_settlements", "settlements", {}, False),
                ("quote_snapshots", "snapshots", {"codes": ["2330"]}, False),
                ("quote_subscribe", "subscribe", {"code": "2330"}, False),
                ("stock_reserve", "reserve_stock", {"code": "2330", "share": 1}, True),
                ("order_cancel", "cancel_order", {"order_id": "ab12"}, True)):
            with self.subTest(method=method):
                setattr(self.api, sdk, expired)
                with self.assertRaises(sc_mod.RpcError) as err:
                    getattr(self.broker, method)(dict(args, session_id=self.sid))
                self.assertTrue(err.exception.data["session_invalid"])
                self.assertEqual(err.exception.data["status_code"], 401)
                self.assertFalse(err.exception.data["retryable"])
                self.assertEqual(err.exception.data["outcome_unknown"], mutation)


class LineCapTest(unittest.TestCase):
    def test_m3_p1_2_reply_and_event_line_cap(self):
        """A reply / event above MAX_LINE_BYTES is never written: an error reply / a counted drop instead."""
        self.assertEqual(sc_mod.MAX_LINE_BYTES, 16 << 20)
        sc = sc_mod.Sidecar({"tier": "sim", "tcp_host": "127.0.0.1", "tcp_port": 0},
                            lambda s: types.SimpleNamespace(methods=lambda: {}))
        sc._reply(7, {"pad": "x" * (16 << 20)}, "order.place")
        err = json.loads(sc.outq.get_nowait().decode("ascii"))["error"]
        self.assertEqual((err["code"], err["data"]["outcome_unknown"], err["data"]["retryable"]), (-32603, True, False))
        sc._reply(8, {"ok": True}, "order.sync")
        self.assertEqual(json.loads(sc.outq.get_nowait().decode("ascii"))["result"], {"ok": True})
        sc.authenticated = True
        sc.emit("evt.tick", {"pad": "y" * (16 << 20)}, droppable=True)
        self.assertEqual((sc.stats["events_invalid"], sc.stats["events_sent"]), (1, 1))  # the evt.log about it
        self.assertEqual(json.loads(sc.outq.get_nowait().decode("ascii"))["method"], "evt.log")


class UsSyntheticDealStrippingTest(unittest.TestCase):
    def setUp(self):
        self.broker = sc_mod.ShioajiBroker(StubSidecar())

    def _us_trade(self, status="Filled", dq=40, avg="147.85", deals=()):
        t = fake_trade(order_id="ord-spcx", deals=deals)
        t.contract.code = "SPCX"
        t.order.price = decimal.Decimal("147.85")
        t.order.quantity = 40
        t.status.status = status
        t.status.order_quantity = 40
        t.status.deal_quantity = dq
        t.status.avg_price = decimal.Decimal(avg)
        t.status.cancel_quantity = 0
        return t

    def test_us_strips_leaked_synthetic_deal_seq1_ts0_alongside_real_fills(self):
        for syn_ts in (0.0, 0, "0", "-0.0", -0.0):
            t = self._us_trade(
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 40, syn_ts),
                    FakeDeal("r1", decimal.Decimal("147.85"), 40, 1797517927.433),
                ]
            )
            w = self.broker._trade_to_wire(t, is_us=True)
            self.assertEqual(w["status"], "Filled")
            self.assertFalse(w.get("deal_data_anomaly"))
            self.assertFalse(w.get("deal_conflict"))
            self.assertFalse(w.get("price_conflict"))
            self.assertEqual(w["priced_filled_qty"], "40")
            self.assertEqual([d["seq"] for d in w["trade"]["status"]["deals"]], ["r1"])
            assert_no_floats(self, w)

        # P1-A: real seq="1" with missing/blank ts (None or "") MUST NOT be stripped as leaked ts=0 synthetic.
        for missing_ts in (None, ""):
            t_cum40 = self._us_trade(
                dq=40,
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 10, missing_ts),
                    FakeDeal("r1", decimal.Decimal("147.85"), 30, 1797517927.433),
                ],
            )
            w_cum40 = self.broker._trade_to_wire(t_cum40, is_us=True)
            self.assertEqual(w_cum40["status"], "Filled")
            self.assertFalse(w_cum40.get("deal_data_anomaly"))
            self.assertEqual([d["seq"] for d in w_cum40["trade"]["status"]["deals"]], ["1", "r1"])
            t_cum30 = self._us_trade(
                dq=30,
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 30, missing_ts),
                    FakeDeal("r1", decimal.Decimal("147.85"), 30, 1797517927.433),
                ],
            )
            t_cum30.order.quantity = t_cum30.status.order_quantity = 30
            w_cum30 = self.broker._trade_to_wire(t_cum30, is_us=True)
            self.assertEqual(w_cum30["status"], "Unknown")
            self.assertTrue(w_cum30.get("deal_data_anomaly"))

            # P1-NEW-01: partial-fill capacity (order_qty=100, dq=30/40) must apply the same rule!
            for pf_deals in (
                [FakeDeal("1", decimal.Decimal("147.85"), 30, missing_ts), FakeDeal("r1", decimal.Decimal("147.85"), 30, 1797517927.433)],
                [FakeDeal("1", decimal.Decimal("147.85"), 30, missing_ts), FakeDeal("r1", decimal.Decimal("147.85"), 10, 1797517927.433)],
            ):
                t_part_bad = self._us_trade(status="PartFilled", dq=30, deals=pf_deals)
                t_part_bad.order.quantity = t_part_bad.status.order_quantity = 100
                w_part_bad = self.broker._trade_to_wire(t_part_bad, is_us=True)
                self.assertEqual(w_part_bad["status"], "Unknown")
                self.assertTrue(w_part_bad.get("deal_data_anomaly"))
                self.assertEqual(w_part_bad["deal_quantity"], 30)

            t_part_ok = self._us_trade(
                status="PartFilled",
                dq=40,
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 10, missing_ts),
                    FakeDeal("r1", decimal.Decimal("147.85"), 30, 1797517927.433),
                ],
            )
            t_part_ok.order.quantity = t_part_ok.status.order_quantity = 100
            w_part_ok = self.broker._trade_to_wire(t_part_ok, is_us=True)
            self.assertEqual(w_part_ok["status"], "PartFilled")
            self.assertFalse(w_part_ok.get("deal_data_anomaly"))
            self.assertEqual(w_part_ok["deal_quantity"], 40)
            self.assertEqual(w_part_ok["priced_filled_qty"], "40")
            self.assertEqual([d["seq"] for d in w_part_ok["trade"]["status"]["deals"]], ["1", "r1"])

        # Partial stale synthetic deal + multi-fill real deals summing to explicit deal_quantity.
        t_multi = self._us_trade(
            avg="147.875",
            deals=[
                FakeDeal("1", decimal.Decimal("147.875"), 10, 0.0),
                FakeDeal("r1", decimal.Decimal("147.8"), 10, 1797517927.100),
                FakeDeal("r2", decimal.Decimal("147.9"), 30, "2026-12-17T14:32:07.433Z"),
            ],
        )
        w_multi = self.broker._trade_to_wire(t_multi, is_us=True)
        self.assertEqual(w_multi["status"], "Filled")
        self.assertFalse(w_multi.get("deal_data_anomaly"))
        self.assertFalse(w_multi.get("deal_conflict"))
        self.assertEqual(w_multi["priced_filled_qty"], "40")
        self.assertEqual((w_multi["deal_min_price"], w_multi["deal_max_price"]), ("147.8", "147.9"))
        self.assertEqual([d["seq"] for d in w_multi["trade"]["status"]["deals"]], ["r1", "r2"])
        assert_no_floats(self, w_multi)

    def test_us_synthetic_strip_negative_boundaries_stay_strict(self):
        # 1) TW must NEVER strip seq="1", ts=0.0 duplicates.
        tw = self._us_trade(
            dq=3,
            avg="100",
            deals=[
                FakeDeal("1", decimal.Decimal("100"), 3, 0.0),
                FakeDeal("r1", decimal.Decimal("100"), 3, 1797517927.433),
            ],
        )
        tw.order.quantity = 3
        tw.status.order_quantity = 3
        w_tw = self.broker._trade_to_wire(tw, is_us=False)
        self.assertTrue(w_tw["deal_data_anomaly"])
        self.assertTrue(w_tw["deal_conflict"])
        self.assertEqual(w_tw["status"], "Unknown")

        # 2) Real duplicate with calendar ts > 0 or small non-zero ts must remain an anomaly.
        for ts_val in (1797517927.1, 17):
            dup = self._us_trade(
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 40, ts_val),
                    FakeDeal("r1", decimal.Decimal("147.85"), 40, 1797517927.433),
                ]
            )
            w_dup = self.broker._trade_to_wire(dup, is_us=True)
            self.assertTrue(w_dup["deal_data_anomaly"])
            self.assertTrue(w_dup["deal_conflict"])
            self.assertEqual(w_dup["status"], "Unknown")

        # 3) Real fills do not sum to deal_quantity -> must NOT strip.
        short = self._us_trade(
            dq=20,
            deals=[
                FakeDeal("1", decimal.Decimal("147.85"), 20, 0.0),
                FakeDeal("r1", decimal.Decimal("147.85"), 15, 1797517927.433),
            ],
        )
        short.order.quantity = short.status.order_quantity = 20
        w_short = self.broker._trade_to_wire(short, is_us=True)
        self.assertTrue(w_short["deal_data_anomaly"])
        self.assertTrue(w_short["deal_conflict"])

        # 4) Conflicting synthetic price vs avg_price -> must NOT strip.
        bad_px = self._us_trade(
            deals=[
                FakeDeal("1", decimal.Decimal("140.00"), 40, 0.0),
                FakeDeal("r1", decimal.Decimal("147.85"), 40, 1797517927.433),
            ]
        )
        w_bad_px = self.broker._trade_to_wire(bad_px, is_us=True)
        self.assertTrue(w_bad_px["deal_data_anomaly"])
        self.assertTrue(w_bad_px["deal_conflict"])

    def test_us_synthetic_strip_tri_state_and_timestamps(self):
        # Codex P1-01 / P2-01: contradictory / unpriced / multi-synthetic payloads quarantine as Unknown+anomaly
        unpriced_syn = self._us_trade(
            deals=[
                FakeDeal("1", decimal.Decimal("0"), 40, "-0.0"),
                FakeDeal("r1", decimal.Decimal("147.85"), 40, "1.797517927433e9"),
            ]
        )
        for bad_t in (
            unpriced_syn,
            self._us_trade(
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 40, -0.0),
                    FakeDeal("1", decimal.Decimal("147.85"), 40, "-0.0"),
                    FakeDeal("r1", decimal.Decimal("147.85"), 40, 1797517927.433),
                ]
            ),
            self._us_trade(
                status="Cancelled",
                dq=20,
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 20, 0.0),
                    FakeDeal("r1", decimal.Decimal("147.85"), 15, 1797517927.433),
                ],
            ),
        ):
            w_bad = self.broker._trade_to_wire(bad_t, is_us=True)
            self.assertTrue(w_bad["deal_data_anomaly"])
            self.assertTrue(w_bad["deal_conflict"])
            self.assertEqual(w_bad["status"], "Unknown")

        # Codex Timestamp Parity: -0.0 / "-0.0" synthetic stripped when real fill uses sci notation or fractional ms!
        for real_ts in ("1.797517927433e9", "1797517927433.5", 1797517927433.5):
            t_ok = self._us_trade(
                deals=[
                    FakeDeal("1", decimal.Decimal("147.85"), 40, "-0.0"),
                    FakeDeal("r1", decimal.Decimal("147.85"), 40, real_ts),
                ]
            )
            w_ok = self.broker._trade_to_wire(t_ok, is_us=True)
            self.assertEqual(w_ok["status"], "Filled")
            self.assertFalse(w_ok.get("deal_data_anomaly"))
            self.assertEqual([d["seq"] for d in w_ok["trade"]["status"]["deals"]], ["r1"])
            assert_no_floats(self, w_ok)


if __name__ == "__main__":
    unittest.main(verbosity=2)
