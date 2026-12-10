#!/usr/bin/env bash
# GridTrader Route C (C++20) one-command production cutover with pre-stop foreign
# DB holder detection, atomic SQLite backup, live health verification, and
# fail-safe automatic rollback to Python on any error or signal.
set -euo pipefail
# Audit P1-5 / P2: ignore SIGPIPE throughout the script so a dead `tee` pipe never kills the shell before EXIT rollback.
trap '' PIPE
umask 077

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CPP_DIR="/home/trader/grid-trader-cpp"
APP_DIR="/home/trader/grid-trader"
DATA_DIR=""
STATIC_DIR=""
SIDECAR_DIR=""
PYTHON_BIN=""
BACKUP_ROOT="/home/trader/grid-trader-backups"
HOST="127.0.0.1"
PORT="8000"
EVAL_MODE="event"
POLL_INTERVAL_MS="10000"
HEALTH_TIMEOUT="30"
BROKER_TIMEOUT="60"
STOP_TIMEOUT="65"
SHIOAJI_VERSION="1.8.0"
DRY_RUN=0
NO_ENABLE=0
FORCE_MARKET_HOURS=0
SKIP_SHIOAJI_CHECK=0
SKIP_BROKER_CHECK=0
EXPECT_LIVE_BROKERS=""
ALLOW_ZERO_LIVE_BROKERS=0

PY_SERVICE="gridtrader.service"
CPP_SERVICE="gridtrader-cpp.service"
UNIT_DST="/etc/systemd/system/${CPP_SERVICE}"
UNIT_TEMPLATE="${SCRIPT_DIR}/${CPP_SERVICE}"
BACKUP_HELPER="${SCRIPT_DIR}/backup_data.py"

TMP_UNIT=""
ROLLBACK_ARMED=0
ROLLBACK_REASON=""
WAS_PY_ACTIVE=""

usage() {
  cat <<'EOF'
Usage: cutover_to_cpp.sh [options]
  --dry-run                 Run all pre-flight checks (incl. foreign DB holder scan) without changes
  --eval-mode MODE          event (default) or poll10s
  --poll-interval-ms MS     Safety-net poll interval in ms (default: 10000; max 60000 for event)
  --cpp-dir DIR             C++20 install dir (default: /home/trader/grid-trader-cpp)
  --app-dir DIR             Existing GridTrader dir (default: /home/trader/grid-trader)
  --data-dir DIR            SQLite + secrets dir (default: <app-dir>/data)
  --static-dir DIR          Frontend dist dir (default: <app-dir>/frontend/dist)
  --sidecar-dir DIR         broker_sidecar dir (default: <cpp-dir>/broker_sidecar)
  --python-bin PATH         Sidecar Python binary (default: <cpp-dir>/sidecar_venv/bin/python)
  --backup-root DIR         Backup base dir (default: /home/trader/grid-trader-backups)
  --port PORT               HTTP listen port (default: 8000)
  --health-timeout SEC      Seconds to wait for /api/health ok (default: 30)
  --broker-timeout SEC      Seconds to wait for configured live brokers to connect (default: 60)
  --shioaji-version VER     Required Shioaji version in sidecar_venv (default: 1.8.0)
  --skip-shioaji-check      Skip importing shioaji (rehearsal / offline test environments only)
  --skip-broker-check       Skip waiting for live brokers in /api/health (offline rehearsal only)
  --expect-live-brokers CSV Comma-separated live accounts that MUST decrypt, connect, and be healthy
                            (e.g. shioaji_live,shioaji_tw_live; auto-discovered when Python /api/accounts is open)
  --allow-zero-live-brokers Allow 0 configured live brokers even when .gridtrader_secrets.enc is non-empty
  --no-enable               Start gridtrader-cpp.service without changing systemd boot enablement
  --force-market-hours      Allow cutover during active TW/US trading hours (NOT recommended)
  -h, --help                Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --eval-mode) EVAL_MODE="$2"; shift 2 ;;
    --poll-interval-ms) POLL_INTERVAL_MS="$2"; shift 2 ;;
    --cpp-dir) CPP_DIR="$2"; shift 2 ;;
    --app-dir) APP_DIR="$2"; shift 2 ;;
    --data-dir) DATA_DIR="$2"; shift 2 ;;
    --static-dir) STATIC_DIR="$2"; shift 2 ;;
    --sidecar-dir) SIDECAR_DIR="$2"; shift 2 ;;
    --python-bin) PYTHON_BIN="$2"; shift 2 ;;
    --backup-root) BACKUP_ROOT="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --health-timeout) HEALTH_TIMEOUT="$2"; shift 2 ;;
    --broker-timeout) BROKER_TIMEOUT="$2"; shift 2 ;;
    --shioaji-version) SHIOAJI_VERSION="$2"; shift 2 ;;
    --no-enable) NO_ENABLE=1; shift ;;
    --force-market-hours) FORCE_MARKET_HOURS=1; shift ;;
    --skip-shioaji-check) SKIP_SHIOAJI_CHECK=1; shift ;;
    --skip-broker-check) SKIP_BROKER_CHECK=1; shift ;;
    --expect-live-brokers) EXPECT_LIVE_BROKERS="$2"; shift 2 ;;
    --allow-zero-live-brokers) ALLOW_ZERO_LIVE_BROKERS=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

DATA_DIR="${DATA_DIR:-${APP_DIR}/data}"
STATIC_DIR="${STATIC_DIR:-${APP_DIR}/frontend/dist}"
SIDECAR_DIR="${SIDECAR_DIR:-${CPP_DIR}/broker_sidecar}"
PYTHON_BIN="${PYTHON_BIN:-${CPP_DIR}/sidecar_venv/bin/python}"
CPP_BIN="${CPP_DIR}/gridtrader_cpp"

if [[ "${EVAL_MODE}" != "event" && "${EVAL_MODE}" != "poll10s" ]]; then
  echo "ERROR: --eval-mode must be 'event' or 'poll10s', got '${EVAL_MODE}'" >&2
  exit 2
fi

if ! [[ "${PORT}" =~ ^[0-9]+$ ]] || [[ "${PORT}" -lt 1 || "${PORT}" -gt 65535 ]]; then
  echo "ERROR: invalid --port: ${PORT}" >&2
  exit 2
fi

if ! [[ "${POLL_INTERVAL_MS}" =~ ^[0-9]+$ ]] || [[ "${POLL_INTERVAL_MS}" -lt 100 ]]; then
  echo "ERROR: invalid --poll-interval-ms: ${POLL_INTERVAL_MS}" >&2
  exit 2
fi
if [[ "${EVAL_MODE}" == "event" && "${POLL_INTERVAL_MS}" -gt 60000 ]]; then
  echo "ERROR: --poll-interval-ms must be <= 60000 with --eval-mode event" >&2
  exit 2
fi

if ! [[ "${HEALTH_TIMEOUT}" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: invalid --health-timeout: ${HEALTH_TIMEOUT}" >&2
  exit 2
fi
if ! [[ "${BROKER_TIMEOUT}" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: invalid --broker-timeout: ${BROKER_TIMEOUT}" >&2
  exit 2
fi

SUDO=""
if [[ "$(id -u)" -ne 0 ]]; then
  SUDO="sudo -n"
fi
CAN_SUDO=0
if [[ -z "${SUDO}" ]] || sudo -n true 2>/dev/null; then
  CAN_SUDO=1
fi

log() { echo "[cutover $(date -u +%H:%M:%SZ)] $*"; }

check_market_hours() {
  python3 - <<'PY'
from datetime import datetime
from zoneinfo import ZoneInfo

now_tw = datetime.now(ZoneInfo("Asia/Taipei"))
now_us = datetime.now(ZoneInfo("America/New_York"))
tw_open = now_tw.weekday() < 5 and (8 * 60 + 25) <= (now_tw.hour * 60 + now_tw.minute) <= (13 * 60 + 35)
us_open = now_us.weekday() < 5 and (9 * 60 + 25) <= (now_us.hour * 60 + now_us.minute) <= (16 * 60 + 5)
if tw_open:
    print(f"TW_ACTIVE ({now_tw.strftime('%Y-%m-%d %H:%M %Z')})")
elif us_open:
    print(f"US_ACTIVE ({now_us.strftime('%Y-%m-%d %H:%M %Z')})")
else:
    print("QUIET")
PY
}

port_is_listening() {
  ss -H -ltn "sport = :${PORT}" 2>/dev/null | grep -q .
}

service_pids() {
  local svc="$1"
  local cg main_pid pids=""
  cg="$(systemctl show -p ControlGroup --value "${svc}" 2>/dev/null || true)"
  if [[ -n "${cg}" && -r "/sys/fs/cgroup${cg}/cgroup.procs" ]]; then
    pids="$(tr '\n' ',' < "/sys/fs/cgroup${cg}/cgroup.procs" | sed 's/,$//')"
  fi
  if [[ -z "${pids}" ]]; then
    main_pid="$(systemctl show -p MainPID --value "${svc}" 2>/dev/null || true)"
    if [[ "${main_pid}" =~ ^[1-9][0-9]*$ ]]; then
      pids="${main_pid}"
    fi
  fi
  echo "${pids}"
}

data_dir_holders() {
  local ignore_csv="${1:-}"
  local runner=(python3)
  if [[ "${CAN_SUDO}" -eq 1 && -n "${SUDO}" ]]; then
    runner=(sudo -n python3)
  fi
  "${runner[@]}" - "${DATA_DIR}" "${ignore_csv}" <<'PY'
import os, sys

target = os.path.realpath(sys.argv[1])
ignore = {p for p in sys.argv[2].split(",") if p.isdigit()}
ignore.add(str(os.getpid()))
holders = []
for pid in os.listdir("/proc"):
    if not pid.isdigit() or pid in ignore:
        continue
    fd_dir = f"/proc/{pid}/fd"
    try:
        fds = os.listdir(fd_dir)
    except OSError:
        continue
    for fd in fds:
        try:
            link = os.readlink(f"{fd_dir}/{fd}")
        except OSError:
            continue
        if not link.startswith(target + "/"):
            continue
        base = os.path.basename(link)
        if base == ".gridtrader.lock" or ".db" in base or ".sqlite3" in base:
            try:
                comm = open(f"/proc/{pid}/comm", "r", encoding="utf-8", errors="replace").read().strip()
            except OSError:
                comm = "?"
            holders.append(f"{pid}({comm}):{base}")
            break
if holders:
    print(" ".join(holders))
    sys.exit(1)
sys.exit(0)
PY
}

wait_for_release() {
  local svc="$1"
  local deadline=$(( $(date +%s) + STOP_TIMEOUT ))
  while [[ "$(date +%s)" -le "${deadline}" ]]; do
    local state
    state="$(systemctl is-active "${svc}" 2>/dev/null || true)"
    if [[ "${state}" != "active" && "${state}" != "deactivating" && "${state}" != "activating" ]]; then
      if ! port_is_listening; then
        if data_dir_holders "" >/dev/null 2>&1; then
          return 0
        fi
      fi
    fi
    sleep 1
  done
  return 1
}

probe_health() {
  local body
  body="$(curl --noproxy '*' -fsS --max-time 3 "http://${HOST}:${PORT}/api/health" 2>/dev/null)" || return 1
  python3 -c '
import json, sys
d = json.loads(sys.argv[1])
ok = d.get("status") == "ok" and d.get("watchdog_alive", True) is True
sys.exit(0 if ok else 1)
' "${body}"
}

probe_spa() {
  local body
  body="$(curl --noproxy '*' -fsS --max-time 3 "http://${HOST}:${PORT}/" 2>/dev/null)" || return 1
  grep -qiE '<div[^>]+id="root"|<!doctype html' <<<"${body}"
}

check_env_parity() {
  # Audit P1-4: compare GRIDTRADER_* variable NAMES ONLY (never read or print values!) between
  # the existing Python systemd unit and the EnvironmentFiles configured for gridtrader-cpp.service.
  local runner=(python3)
  if [[ "${CAN_SUDO}" -eq 1 && -n "${SUDO}" ]]; then
    runner=(sudo -n python3)
  fi
  "${runner[@]}" - "${PY_SERVICE}" "${APP_DIR}/.env" "${CPP_DIR}/gridtrader-cpp.env" <<'PY'
import os, re, shlex, subprocess, sys

py_svc, app_env, cpp_env = sys.argv[1], sys.argv[2], sys.argv[3]
key_re = re.compile(r"^(?:export\s+)?(GRIDTRADER_[A-Z0-9_]+)\s*=")

def keys_from_file(path):
    keys = set()
    if not path or not os.path.isfile(path):
        return keys
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#"):
                    continue
                m = key_re.match(s)
                if m:
                    keys.add(m.group(1))
    except OSError:
        pass
    return keys

py_keys = set()
try:
    out = subprocess.check_output(
        ["systemctl", "show", "-p", "Environment", "-p", "EnvironmentFiles", py_svc],
        stderr=subprocess.PIPE,
        text=True,
    )
except Exception as exc:
    print(f"systemctl_show_failed({exc})")
    sys.exit(1)

for line in out.splitlines():
    if line.startswith("Environment="):
        raw = line[len("Environment="):].strip()
        if raw:
            try:
                toks = shlex.split(raw)
            except ValueError:
                toks = raw.split()
            for tok in toks:
                if "=" in tok:
                    k = tok.split("=", 1)[0]
                    if k.startswith("GRIDTRADER_"):
                        py_keys.add(k)
    elif line.startswith("EnvironmentFiles="):
        raw = line[len("EnvironmentFiles="):].strip()
        for tok in raw.split():
            if tok.startswith("("):
                continue
            p = tok.lstrip("-")
            py_keys |= keys_from_file(p)

cpp_keys = keys_from_file(app_env) | keys_from_file(cpp_env)
missing = sorted(py_keys - cpp_keys)
if missing:
    print(" ".join(missing))
    sys.exit(1)
sys.exit(0)
PY
}

check_no_restarts() {
  local svc="$1"
  local nr
  nr="$(systemctl show -p NRestarts --value "${svc}" 2>/dev/null || echo 0)"
  [[ "${nr}" == "0" ]]
}

discover_expected_live_brokers() {
  # Best-effort pre-cutover discovery from running Python /api/accounts (when unauthenticated); never prints secrets.
  local body
  body="$(curl --noproxy '*' -fsS --max-time 3 "http://${HOST}:${PORT}/api/accounts" 2>/dev/null || true)"
  [[ -z "${body}" ]] && return 0
  python3 -c '
import json, sys
try:
    d = json.loads(sys.argv[1])
except Exception:
    sys.exit(0)
accts = d.get("accounts")
if not isinstance(accts, list):
    sys.exit(0)
found = []
for a in accts:
    if isinstance(a, dict) and a.get("is_live") and (a.get("has_credentials") or a.get("connected")):
        aid = str(a.get("account_id") or "").strip()
        if aid:
            found.append(aid)
print(",".join(found))
' "${body}" 2>/dev/null || true
}

probe_live_brokers() {
  local body
  body="$(curl --noproxy '*' -fsS --max-time 3 "http://${HOST}:${PORT}/api/health" 2>/dev/null)" || return 1
  local has_enc=0
  if [[ -s "${DATA_DIR}/.gridtrader_secrets.enc" ]]; then
    has_enc=1
  fi
  python3 -c '
import json, sys
d = json.loads(sys.argv[1])
expected = [x.strip() for x in sys.argv[2].split(",") if x.strip()]
has_enc = sys.argv[3] == "1"
allow_zero = sys.argv[4] == "1"
if d.get("status") != "ok" or d.get("watchdog_alive", True) is not True:
    sys.exit(1)
# Audit P1-4: fail CLOSED whenever secrets decryption failed (e.g. wrong GRIDTRADER_MASTER_KEY)
if d.get("secrets_decrypt_failed") is True:
    sys.exit(1)
lb = d.get("live_brokers")
if not isinstance(lb, dict):
    sys.exit(1)
configured_cnt = 0
for aid, info in lb.items():
    if not isinstance(info, dict):
        sys.exit(1)
    if info.get("configured") is True:
        configured_cnt += 1
        if not (info.get("connected") is True and info.get("healthy") is True):
            sys.exit(1)
for aid in expected:
    info = lb.get(aid)
    if not isinstance(info, dict):
        sys.exit(1)
    if not (info.get("configured") is True and info.get("connected") is True and info.get("healthy") is True):
        sys.exit(1)
if not expected and has_enc and not allow_zero and configured_cnt == 0:
    sys.exit(1)
sys.exit(0)
' "${body}" "${EXPECT_LIVE_BROKERS}" "${has_enc}" "${ALLOW_ZERO_LIVE_BROKERS}"
}

wait_for_live_brokers() {
  local svc="$1"
  local deadline=$(( $(date +%s) + BROKER_TIMEOUT ))
  while [[ "$(date +%s)" -le "${deadline}" ]]; do
    if [[ -n "${svc}" ]] && { ! systemctl is-active --quiet "${svc}" || ! check_no_restarts "${svc}"; }; then
      return 1
    fi
    if probe_live_brokers; then
      return 0
    fi
    sleep 1
  done
  return 1
}

wait_for_health() {
  local svc="$1"
  local check_restarts="${2:-0}"
  local deadline=$(( $(date +%s) + HEALTH_TIMEOUT ))
  while [[ "$(date +%s)" -le "${deadline}" ]]; do
    if [[ -n "${svc}" ]] && ! systemctl is-active --quiet "${svc}"; then
      return 1
    fi
    if [[ "${check_restarts}" -eq 1 && -n "${svc}" ]] && ! check_no_restarts "${svc}"; then
      return 1
    fi
    if probe_health; then
      return 0
    fi
    sleep 1
  done
  return 1
}

render_unit_file() {
  local out_file="$1"
  python3 - "${UNIT_TEMPLATE}" "${out_file}" "${APP_DIR}" "${CPP_DIR}" "${CPP_BIN}" "${HOST}" "${PORT}" "${DATA_DIR}" "${STATIC_DIR}" "${SIDECAR_DIR}" "${PYTHON_BIN}" "${EVAL_MODE}" "${POLL_INTERVAL_MS}" <<'PY'
import sys
from pathlib import Path

tpl, out, app_dir, cpp_dir, cpp_bin, host, port, data_dir, static_dir, sidecar_dir, py_bin, eval_mode, poll_ms = sys.argv[1:]

def sd_quote(val: str) -> str:
    if any(ch in val for ch in ' \t\n\r"\'\\'):
        escaped = val.replace("\\", "\\\\").replace('"', '\\"')
        return f'"{escaped}"'
    return val

text = Path(tpl).read_text(encoding="utf-8")
exec_line = (
    f"ExecStart={sd_quote(cpp_bin)} \\\n"
    f"  --host {sd_quote(host)} \\\n"
    f"  --port {port} \\\n"
    f"  --data-dir {sd_quote(data_dir)} \\\n"
    f"  --static-dir {sd_quote(static_dir)} \\\n"
    f"  --sidecar-dir {sd_quote(sidecar_dir)} \\\n"
    f"  --python-bin {sd_quote(py_bin)} \\\n"
    f"  --eval-mode {eval_mode} \\\n"
    f"  --poll-interval-ms {poll_ms}"
)
lines = text.splitlines()
out_lines = []
i = 0
replaced = False
while i < len(lines):
    line = lines[i]
    if line.startswith("WorkingDirectory="):
        out_lines.append(f"WorkingDirectory={app_dir}")
        i += 1
    elif line == "EnvironmentFile=-/home/trader/grid-trader/.env":
        out_lines.append(f"EnvironmentFile=-{app_dir}/.env")
        i += 1
    elif line == "EnvironmentFile=-/home/trader/grid-trader-cpp/gridtrader-cpp.env":
        out_lines.append(f"EnvironmentFile=-{cpp_dir}/gridtrader-cpp.env")
        i += 1
    elif line.startswith("ExecStart="):
        out_lines.append(exec_line)
        replaced = True
        i += 1
        while i < len(lines) and (lines[i].startswith("  ") or lines[i].startswith("\t")):
            i += 1
    else:
        out_lines.append(line)
        i += 1
if not replaced:
    raise SystemExit("ExecStart not found in template")
Path(out).write_text("\n".join(out_lines) + "\n", encoding="utf-8")
PY
}

ensure_logs_dir() {
  python3 - "${DATA_DIR}" <<'PY'
import os, sys
from pathlib import Path

data_dir = Path(sys.argv[1])
logs_dir = data_dir / "logs"
logs_dir.mkdir(parents=True, exist_ok=True)
os.chmod(logs_dir, 0o700)
if os.name == "posix" and os.geteuid() == 0:
    st = data_dir.stat()
    os.chown(logs_dir, st.st_uid, st.st_gid)
PY
}

run_auto_rollback() {
  # Audit P1-5: ignore INT/TERM/HUP/PIPE immediately so Ctrl-C or broken `tee` pipe can NEVER abort rollback!
  trap '' INT TERM HUP PIPE
  local reason="$1"
  ROLLBACK_ARMED=0
  set +e
  mkdir -p "${BACKUP_ROOT}" 2>/dev/null || true
  local rb_file="${BACKUP_ROOT}/rollback-$(date -u +%Y%m%d-%H%M%S).log"
  rb_say() {
    local line="[cutover-rollback $(date -u +%H:%M:%SZ)] $*"
    printf '%s\n' "${line}" >>"${rb_file}" 2>/dev/null || true
    printf '%s\n' "${line}" >&2 2>/dev/null || true
  }
  rb_say "ERROR: ${reason}"
  rb_say "ROLLBACK: stopping ${CPP_SERVICE} and restoring ${PY_SERVICE}..."
  ${SUDO} systemctl stop "${CPP_SERVICE}" >>"${rb_file}" 2>&1 || true
  ${SUDO} journalctl -u "${CPP_SERVICE}" -n 50 --no-pager >>"${rb_file}" 2>&1 || true
  if ! wait_for_release "${CPP_SERVICE}" >>"${rb_file}" 2>&1; then
    rb_say "CRITICAL: ${CPP_SERVICE} still holds port :${PORT} or ${DATA_DIR} after ${STOP_TIMEOUT}s — refusing to start ${PY_SERVICE} to prevent split-brain (log: ${rb_file})."
    return 1
  fi
  if [[ "${WAS_PY_ACTIVE}" == "active" || "${WAS_PY_ACTIVE}" == "activating" ]]; then
    ${SUDO} systemctl unmask "${PY_SERVICE}" >>"${rb_file}" 2>&1 || true
    ${SUDO} systemctl start "${PY_SERVICE}" >>"${rb_file}" 2>&1 || true
    if wait_for_health "${PY_SERVICE}" 0; then
      rb_say "AUTO-ROLLBACK SUCCEEDED: ${PY_SERVICE} is back up and healthy on :${PORT} (log: ${rb_file})."
    else
      rb_say "CRITICAL: AUTO-ROLLBACK FAILED — ${PY_SERVICE} did NOT pass /api/health! Investigate immediately (log: ${rb_file})."
    fi
  else
    rb_say "NOTE: ${PY_SERVICE} was not active before cutover (state=${WAS_PY_ACTIVE}); left stopped (log: ${rb_file})."
  fi
}

on_exit() {
  local rc=$?
  if [[ -n "${TMP_UNIT}" && -f "${TMP_UNIT}" ]]; then
    rm -f "${TMP_UNIT}"
  fi
  if [[ "${ROLLBACK_ARMED}" -eq 1 && "${rc}" -ne 0 ]]; then
    run_auto_rollback "${ROLLBACK_REASON:-unexpected failure or signal (exit=${rc})}"
  fi
}

on_signal() {
  ROLLBACK_REASON="interrupted by signal during cutover"
  exit 130
}

trap on_exit EXIT
trap on_signal INT TERM HUP

fail_with_rollback() {
  ROLLBACK_REASON="$1"
  exit 1
}

# --- Step 1: Read-only pre-flight checks (BEFORE stopping anything) ---
log "Step 1/5: Running pre-flight checks (read-only)..."

for cmd in python3 curl ss systemctl; do
  if ! command -v "${cmd}" >/dev/null 2>&1; then
    echo "ERROR: required command missing: ${cmd}" >&2
    exit 1
  fi
done

if [[ ! -x "${CPP_BIN}" ]]; then
  echo "ERROR: C++20 binary not found or not executable: ${CPP_BIN}" >&2
  exit 1
fi
"${CPP_BIN}" --help >/dev/null 2>&1
log "  OK: gridtrader_cpp binary executes (GLIBC compatible)"

if [[ ! -f "${SIDECAR_DIR}/sidecar.py" ]]; then
  echo "ERROR: broker sidecar not found: ${SIDECAR_DIR}/sidecar.py" >&2
  exit 1
fi
if [[ ! -x "${PYTHON_BIN}" ]]; then
  echo "ERROR: sidecar Python binary not found: ${PYTHON_BIN}" >&2
  exit 1
fi
"${PYTHON_BIN}" -B -m py_compile "${SIDECAR_DIR}/sidecar.py"
if [[ "${SKIP_SHIOAJI_CHECK}" -eq 0 ]]; then
  SJ_VER="$("${PYTHON_BIN}" -I -c 'import shioaji; print(shioaji.__version__)')"
  if [[ "${SJ_VER}" != "${SHIOAJI_VERSION}" ]]; then
    echo "ERROR: sidecar_venv has shioaji==${SJ_VER}, expected shioaji==${SHIOAJI_VERSION}" >&2
    exit 1
  fi
  log "  OK: sidecar_venv python + shioaji==${SJ_VER} + sidecar.py syntax"
else
  log "  OK: sidecar python + sidecar.py syntax (shioaji check skipped)"
fi

if [[ ! -d "${DATA_DIR}" ]]; then
  echo "ERROR: data dir not found: ${DATA_DIR}" >&2
  exit 1
fi
if [[ ! -f "${STATIC_DIR}/index.html" ]]; then
  echo "ERROR: frontend dist index.html not found: ${STATIC_DIR}/index.html" >&2
  exit 1
fi
if [[ ! -f "${UNIT_TEMPLATE}" ]]; then
  echo "ERROR: systemd unit template not found: ${UNIT_TEMPLATE}" >&2
  exit 1
fi
if [[ ! -f "${BACKUP_HELPER}" ]]; then
  echo "ERROR: backup helper not found: ${BACKUP_HELPER}" >&2
  exit 1
fi
log "  OK: data_dir, frontend/dist, unit template, backup_data.py present"

PY_PIDS="$(service_pids "${PY_SERVICE}")"
if ! FOREIGN_HOLDERS="$(data_dir_holders "${PY_PIDS}")"; then
  echo "ERROR: foreign process(es) hold files in ${DATA_DIR} before cutover: ${FOREIGN_HOLDERS}" >&2
  echo "       Stop those processes (e.g. --readonly viewer or sqlite session) and retry." >&2
  exit 1
fi
log "  OK: zero foreign processes holding ${DATA_DIR} databases"

if ! MISSING_ENV_KEYS="$(check_env_parity)"; then
  echo "ERROR: GRIDTRADER_* env key(s) present in ${PY_SERVICE} are missing from ${APP_DIR}/.env and ${CPP_DIR}/gridtrader-cpp.env: ${MISSING_ENV_KEYS}" >&2
  echo "       Copy those variables into ${CPP_DIR}/gridtrader-cpp.env (mode 600) before cutting over." >&2
  exit 1
fi
log "  OK: GRIDTRADER_* environment parity verified against ${PY_SERVICE}"

MARKET_STATE="$(check_market_hours)"
if [[ "${MARKET_STATE}" != "QUIET" ]]; then
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    log "  WARN: active market window detected: ${MARKET_STATE} (dry-run continues; real cutover requires --force-market-hours)"
  elif [[ "${FORCE_MARKET_HOURS}" -eq 0 ]]; then
    echo "ERROR: refusing cutover during active market window (${MARKET_STATE}). Wait for market close or pass --force-market-hours." >&2
    exit 1
  else
    log "  WARN: proceeding during active market window (${MARKET_STATE}) due to --force-market-hours"
  fi
else
  log "  OK: outside active TW/US regular market hours"
fi

if [[ "${CAN_SUDO}" -eq 0 ]]; then
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    log "  WARN: passwordless sudo not active right now (real cutover requires 'sudo -v' or NOPASSWD)"
  else
    echo "ERROR: passwordless sudo is required for systemctl cutover (run 'sudo -v' first)" >&2
    exit 1
  fi
fi

TMP_UNIT="$(mktemp /tmp/gridtrader-cpp.service.XXXXXX)"
render_unit_file "${TMP_UNIT}"

if [[ "${DRY_RUN}" -eq 1 ]]; then
  log "DRY-RUN PASSED. Planned cutover:"
  log "  1. Ensure ${BACKUP_ROOT} (0700) & ${DATA_DIR}/logs (0700), then stop ${PY_SERVICE} (auto-rollback armed)"
  log "  2. Atomic SQLite + secrets backup -> ${BACKUP_ROOT}/pre-cpp-<timestamp>/"
  log "  3. Install ${UNIT_DST} (--eval-mode ${EVAL_MODE} --poll-interval-ms ${POLL_INTERVAL_MS})"
  log "  4. Start ${CPP_SERVICE} and verify GET /api/health (status==ok, watchdog_alive==true) + GET / (SPA)"
  log "  5. Auto-rollback to ${PY_SERVICE} on any error, timeout, or signal"
  exit 0
fi

# Prepare directories BEFORE stopping Python so directory/permission errors never cause downtime.
mkdir -p "${BACKUP_ROOT}"
chmod 700 "${BACKUP_ROOT}"
ensure_logs_dir

WAS_PY_ACTIVE="$(systemctl is-active "${PY_SERVICE}" 2>/dev/null || true)"
if [[ "${SKIP_BROKER_CHECK}" -eq 0 && -z "${EXPECT_LIVE_BROKERS}" && "${WAS_PY_ACTIVE}" == "active" ]]; then
  AUTO_LIVE="$(discover_expected_live_brokers)"
  if [[ -n "${AUTO_LIVE}" ]]; then
    EXPECT_LIVE_BROKERS="${AUTO_LIVE}"
    log "  Auto-discovered configured live brokers from ${PY_SERVICE}: ${EXPECT_LIVE_BROKERS}"
  fi
fi
BACKUP_DIR="${BACKUP_ROOT}/pre-cpp-$(date -u +%Y%m%d-%H%M%S)"

# Arm fail-safe auto-rollback BEFORE stopping Python so ANY subsequent error or signal restores Python.
ROLLBACK_ARMED=1

# --- Step 2: Stop Python backend cleanly ---
log "Step 2/5: Stopping ${PY_SERVICE} (prior state: ${WAS_PY_ACTIVE})..."
if [[ "${WAS_PY_ACTIVE}" == "active" || "${WAS_PY_ACTIVE}" == "activating" ]]; then
  ${SUDO} systemctl stop "${PY_SERVICE}"
fi
if ! wait_for_release "${PY_SERVICE}"; then
  HOLDERS="$(data_dir_holders "" 2>&1 || true)"
  fail_with_rollback "port :${PORT} or ${DATA_DIR} did not release within ${STOP_TIMEOUT}s (holders: ${HOLDERS})"
fi
log "  OK: ${PY_SERVICE} stopped, port :${PORT} free, zero open DB handles"

# --- Step 3: Atomic SQLite + secrets backup ---
log "Step 3/5: Creating verified atomic backup at ${BACKUP_DIR}..."
BACKUP_CMD=(python3 "${BACKUP_HELPER}" backup --data-dir "${DATA_DIR}" --out-dir "${BACKUP_DIR}")
if [[ "$(id -u)" -eq 0 ]]; then
  DATA_OWNER="$(stat -c '%U' "${DATA_DIR}" 2>/dev/null || true)"
  if [[ -n "${DATA_OWNER}" && "${DATA_OWNER}" != "root" && "${DATA_OWNER}" != "UNKNOWN" ]]; then
    if command -v runuser >/dev/null 2>&1 && runuser -u "${DATA_OWNER}" -- test -w "${BACKUP_ROOT}" 2>/dev/null; then
      BACKUP_CMD=(runuser -u "${DATA_OWNER}" -- python3 "${BACKUP_HELPER}" backup --data-dir "${DATA_DIR}" --out-dir "${BACKUP_DIR}")
    elif command -v sudo >/dev/null 2>&1 && sudo -u "${DATA_OWNER}" -- test -w "${BACKUP_ROOT}" 2>/dev/null; then
      BACKUP_CMD=(sudo -u "${DATA_OWNER}" -- python3 "${BACKUP_HELPER}" backup --data-dir "${DATA_DIR}" --out-dir "${BACKUP_DIR}")
    fi
  fi
fi
if ! "${BACKUP_CMD[@]}"; then
  fail_with_rollback "atomic backup failed before starting C++20"
fi

# --- Step 4: Install and start C++20 systemd unit ---
log "Step 4/5: Installing ${UNIT_DST} and starting ${CPP_SERVICE} (--eval-mode ${EVAL_MODE})..."
${SUDO} install -m 0644 "${TMP_UNIT}" "${UNIT_DST}"
${SUDO} systemctl daemon-reload
if ! ${SUDO} systemctl start "${CPP_SERVICE}"; then
  fail_with_rollback "systemctl start ${CPP_SERVICE} returned non-zero"
fi

# --- Step 5: Verify live health, SPA serving, live broker connectivity, and zero restarts ---
log "Step 5/5: Verifying http://${HOST}:${PORT}/api/health, SPA, NRestarts=0, and live brokers..."
if ! wait_for_health "${CPP_SERVICE}" 1; then
  fail_with_rollback "${CPP_SERVICE} failed /api/health or restarted within ${HEALTH_TIMEOUT}s"
fi
if ! probe_spa; then
  fail_with_rollback "${CPP_SERVICE} failed SPA / HTML check"
fi
if [[ "${SKIP_BROKER_CHECK}" -eq 0 ]]; then
  log "  Waiting up to ${BROKER_TIMEOUT}s for configured live brokers to report connected & healthy..."
  if ! wait_for_live_brokers "${CPP_SERVICE}"; then
    fail_with_rollback "${CPP_SERVICE} configured live broker(s) did not connect/become healthy within ${BROKER_TIMEOUT}s"
  fi
  log "  OK: all configured live brokers connected & healthy"
else
  log "  NOTE: live broker connectivity check skipped (--skip-broker-check)"
fi
sleep 2
if ! systemctl is-active --quiet "${CPP_SERVICE}" || ! check_no_restarts "${CPP_SERVICE}" || ! probe_health; then
  fail_with_rollback "${CPP_SERVICE} failed 2s stability / NRestarts=0 re-check"
fi
if [[ "${SKIP_BROKER_CHECK}" -eq 0 ]] && ! probe_live_brokers; then
  fail_with_rollback "${CPP_SERVICE} live broker(s) dropped during 2s stability re-check"
fi

# Disarm auto-rollback: C++20 is verified live and healthy.
ROLLBACK_ARMED=0

if [[ "${NO_ENABLE}" -eq 0 ]]; then
  if ! ${SUDO} systemctl disable "${PY_SERVICE}" >/dev/null 2>&1; then
    log "  WARN: failed to disable ${PY_SERVICE} (check 'systemctl is-enabled ${PY_SERVICE}')"
  fi
  # Audit P1-6: mask the Python unit so a routine script or accidental start can NEVER silently flip trading back to Python.
  if ! ${SUDO} systemctl mask "${PY_SERVICE}" >/dev/null 2>&1; then
    log "  WARN: failed to mask ${PY_SERVICE} (check 'systemctl is-enabled ${PY_SERVICE}')"
  fi
  if ! ${SUDO} systemctl enable "${CPP_SERVICE}" >/dev/null 2>&1; then
    log "  WARN: failed to enable ${CPP_SERVICE} (check 'systemctl is-enabled ${CPP_SERVICE}')"
  fi
fi

log "CUTOVER SUCCEEDED: ${CPP_SERVICE} is active and healthy on http://${HOST}:${PORT} (--eval-mode ${EVAL_MODE})"
log "Backup saved at  : ${BACKUP_DIR}"
log "1-cmd rollback   : ${SCRIPT_DIR}/rollback_to_python.sh"
