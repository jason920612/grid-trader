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
        self.stock_account = FakeOrderObj(person_id="A123456789", account_id="0000001", broker_id="9A95")
        self.Contracts = FakeOrderObj(Stocks={"2330": FakeContract()})
        self.place_calls, self.cancel_calls, self.update_calls = [], [], 0
        self.place_exc = self.cancel_exc = self.update_exc = None
        self.trades = [fake_trade(deals=[FakeDeal("d1", D("2255.5"), 1, 1733272862000000000)])]

    def place_order(self, contract, order, timeout=None):
        self.place_calls.append((contract, order, timeout))
        if self.place_exc is not None:
            raise self.place_exc
        return fake_trade("new01")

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

    def test_cancel_paths(self):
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
        self.assertEqual((ctx.exception.data["retryable"], ctx.exception.data["outcome_unknown"]), (False, True))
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
        for name, cls in (("order", "order"), ("status", "status")):
            self.assertTrue(set(trade[name]) <= set(sc_mod.TRADE_WIRE_FIELDS[cls]) | {"account", "deals"}, name)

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


if __name__ == "__main__":
    unittest.main(verbosity=2)
