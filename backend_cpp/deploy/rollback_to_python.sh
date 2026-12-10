#!/usr/bin/env bash
# GridTrader one-command rollback from C++20 (gridtrader-cpp.service) back to
# Python FastAPI (gridtrader.service). Always permitted (even during market hours).
# Scans for foreign DB holders and validates backup integrity BEFORE stopping C++20.
# By default keeps the live SQLite databases intact (schema is 100% compatible) so
# fills/orders recorded while running C++20 are preserved; pass --restore-backup DIR
# ONLY if you explicitly want to rewind the databases to a pre-cutover snapshot.
set -euo pipefail
# V-P1-13: ignore SIGPIPE immediately so SSH disconnect / broken tee pipe never aborts rollback.
trap '' PIPE

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_DIR="/home/trader/grid-trader"
DATA_DIR=""
HOST="127.0.0.1"
PORT="8000"
STOP_TIMEOUT="65"
HEALTH_TIMEOUT="30"
BACKUP_ROOT="/home/trader/grid-trader-backups"
RESTORE_BACKUP=""
DRY_RUN=0
NO_ENABLE=0

PY_SERVICE="gridtrader.service"
CPP_SERVICE="gridtrader-cpp.service"
BACKUP_HELPER="${SCRIPT_DIR}/backup_data.py"
LOG_FILE=""
CPP_STOPPED=0

usage() {
  cat <<'EOF'
Usage: rollback_to_python.sh [options]
  --dry-run                 Print rollback plan & run all read-only preflight checks without changing services
  --app-dir DIR             GridTrader dir (default: /home/trader/grid-trader)
  --data-dir DIR            SQLite + secrets dir (default: <app-dir>/data)
  --port PORT               HTTP listen port (default: 8000)
  --health-timeout SEC      Seconds to wait for Python /api/health ok (default: 30)
  --restore-backup DIR      Optional: restore SQLite + secrets from a pre-cutover backup dir
                            (verified read-only before stopping C++20; archives current data/ best-effort first)
  --no-enable               Do not modify systemd boot enablement
  -h, --help                Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --app-dir) APP_DIR="$2"; shift 2 ;;
    --data-dir) DATA_DIR="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --health-timeout) HEALTH_TIMEOUT="$2"; shift 2 ;;
    --restore-backup) RESTORE_BACKUP="$2"; shift 2 ;;
    --no-enable) NO_ENABLE=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

DATA_DIR="${DATA_DIR:-${APP_DIR}/data}"

if ! [[ "${PORT}" =~ ^[0-9]+$ ]] || [[ "${PORT}" -lt 1 || "${PORT}" -gt 65535 ]]; then
  echo "ERROR: invalid --port: ${PORT}" >&2
  exit 2
fi
if ! [[ "${HEALTH_TIMEOUT}" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: invalid --health-timeout: ${HEALTH_TIMEOUT}" >&2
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

log() {
  local line="[rollback $(date -u +%H:%M:%SZ)] $*"
  echo "${line}" || true
  if [[ -n "${LOG_FILE}" ]]; then
    printf '%s\n' "${line}" >> "${LOG_FILE}" 2>/dev/null || true
  fi
}

err() {
  local line="ERROR: $*"
  echo "${line}" >&2 || true
  if [[ -n "${LOG_FILE}" ]]; then
    printf '%s\n' "${line}" >> "${LOG_FILE}" 2>/dev/null || true
  fi
}

on_exit() {
  local rc=$?
  if [[ "${rc}" -ne 0 && "${CPP_STOPPED}" -eq 1 ]]; then
    err "Rollback aborted AFTER ${CPP_SERVICE} was stopped (exit=${rc})."
    err "Verify which service is active: systemctl status ${PY_SERVICE} ${CPP_SERVICE}"
    err "To manually start Python: sudo systemctl unmask ${PY_SERVICE} && sudo systemctl start ${PY_SERVICE}"
    err "Or to restart C++20:     sudo systemctl start ${CPP_SERVICE}"
    if [[ -n "${LOG_FILE}" ]]; then
      err "Rollback log saved at: ${LOG_FILE}"
    fi
  fi
}
trap on_exit EXIT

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
      if ! port_is_listening && data_dir_holders "" >/dev/null 2>&1; then
        return 0
      fi
    fi
    sleep 1
  done
  return 1
}

probe_health() {
  local body
  # V-P1-13: always bypass proxy env vars for loopback health check
  body="$(curl --noproxy '*' -fsS --max-time 3 "http://${HOST}:${PORT}/api/health" 2>/dev/null)" || return 1
  python3 -c 'import json,sys; d=json.loads(sys.argv[1]); sys.exit(0 if d.get("status") == "ok" else 1)' "${body}"
}

# ----------------------------------------------------------------------------
# Pre-stop read-only preflight checks (NEVER stop C++20 if any preflight fails)
# ----------------------------------------------------------------------------
for cmd in python3 curl ss systemctl; do
  if ! command -v "${cmd}" >/dev/null 2>&1; then
    err "required command not found: ${cmd}"
    exit 2
  fi
done

if [[ ! -d "${DATA_DIR}" ]]; then
  err "data dir does not exist: ${DATA_DIR}"
  exit 2
fi

if ! systemctl list-unit-files "${PY_SERVICE}" 2>/dev/null | grep -q "${PY_SERVICE}"; then
  err "target Python systemd unit not installed: ${PY_SERVICE}"
  exit 2
fi

if [[ -n "${RESTORE_BACKUP}" ]]; then
  if [[ ! -d "${RESTORE_BACKUP}" ]]; then
    err "--restore-backup directory does not exist: ${RESTORE_BACKUP}"
    exit 2
  fi
  if [[ ! -f "${BACKUP_HELPER}" ]]; then
    err "backup helper missing: ${BACKUP_HELPER}"
    exit 2
  fi
  log "Preflight: verifying backup manifest, SHA-256 digests, and SQLite integrity in ${RESTORE_BACKUP}..."
  if ! python3 "${BACKUP_HELPER}" verify --backup-dir "${RESTORE_BACKUP}" >/dev/null; then
    err "backup verification failed for ${RESTORE_BACKUP}; refusing to stop ${CPP_SERVICE}"
    exit 2
  fi
fi

if [[ "${CAN_SUDO}" -eq 0 ]]; then
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    log "  WARN: passwordless sudo not active right now (real rollback requires 'sudo -v' or NOPASSWD)"
  else
    err "passwordless sudo is required for systemctl rollback (run 'sudo -v' first)"
    exit 1
  fi
fi

CPP_PIDS="$(service_pids "${CPP_SERVICE}")"
if ! FOREIGN_HOLDERS="$(data_dir_holders "${CPP_PIDS}")"; then
  err "foreign process(es) hold files in ${DATA_DIR} before rollback: ${FOREIGN_HOLDERS}"
  err "Stop those processes and retry (leaving ${CPP_SERVICE} untouched)."
  exit 1
fi

if [[ "${DRY_RUN}" -eq 1 ]]; then
  log "DRY-RUN. Planned rollback:"
  log "  0. Verified tools, ${PY_SERVICE} unit, zero foreign processes holding ${DATA_DIR}"
  if [[ -n "${RESTORE_BACKUP}" ]]; then
    log "     Verified backup integrity & manifest in ${RESTORE_BACKUP}"
  fi
  log "  1. Stop ${CPP_SERVICE} and wait up to ${STOP_TIMEOUT}s for clean shutdown (WAL checkpoint + lock release)"
  if [[ -n "${RESTORE_BACKUP}" ]]; then
    log "  2. Archive current ${DATA_DIR} (best-effort) -> ${BACKUP_ROOT}/pre-rollback-<timestamp>/, then restore ${RESTORE_BACKUP}"
  else
    log "  2. Keep current ${DATA_DIR} untouched (100% SQLite schema compatible with Python)"
  fi
  log "  3. Start ${PY_SERVICE} and verify http://${HOST}:${PORT}/api/health == ok"
  exit 0
fi

# Prepare persistent rollback log & verify BACKUP_ROOT writability BEFORE stopping C++20.
mkdir -p "${BACKUP_ROOT}"
chmod 700 "${BACKUP_ROOT}"
if [[ ! -w "${BACKUP_ROOT}" ]]; then
  err "backup/log directory is not writable: ${BACKUP_ROOT}"
  exit 2
fi
LOG_FILE="${BACKUP_ROOT}/rollback-manual-$(date -u +%Y%m%d-%H%M%S).log"
umask 077
: > "${LOG_FILE}"
chmod 600 "${LOG_FILE}"

# V-P1-7: when invoked as root, run backup_data.py backup as DATA_DIR's owner (when writable) so root never creates -shm.
run_backup_as_data_owner() {
  if [[ "$(id -u)" -eq 0 ]]; then
    local owner
    owner="$(stat -c '%U' "${DATA_DIR}" 2>/dev/null || true)"
    if [[ -n "${owner}" && "${owner}" != "root" && "${owner}" != "UNKNOWN" ]]; then
      if command -v runuser >/dev/null 2>&1 && runuser -u "${owner}" -- test -w "${BACKUP_ROOT}" 2>/dev/null; then
        runuser -u "${owner}" -- python3 "${BACKUP_HELPER}" "$@"
        return $?
      elif command -v sudo >/dev/null 2>&1 && sudo -u "${owner}" -- test -w "${BACKUP_ROOT}" 2>/dev/null; then
        sudo -u "${owner}" -- python3 "${BACKUP_HELPER}" "$@"
        return $?
      fi
    fi
  fi
  python3 "${BACKUP_HELPER}" "$@"
}

# V-P1-13 / D10-P2-4: ignore HUP/INT/TERM across the stop -> restore -> start critical window so SSH drop or Ctrl-C cannot leave both services down.
trap '' HUP INT TERM
log "Rollback log: ${LOG_FILE}"
log "Step 1/3: Stopping ${CPP_SERVICE}..."
CPP_STOPPED=1
${SUDO} systemctl stop "${CPP_SERVICE}" 2>/dev/null || true
if ! wait_for_release "${CPP_SERVICE}"; then
  HOLDERS="$(data_dir_holders "" 2>&1 || true)"
  err "${CPP_SERVICE} did not release port :${PORT} or ${DATA_DIR} within ${STOP_TIMEOUT}s (holders: ${HOLDERS})"
  exit 1
fi
log "  OK: ${CPP_SERVICE} stopped cleanly, port :${PORT} and ${DATA_DIR} released"

if [[ -n "${RESTORE_BACKUP}" ]]; then
  SAFETY_SNAP="${BACKUP_ROOT}/pre-rollback-$(date -u +%Y%m%d-%H%M%S)"
  log "Step 2/3: Archiving current data (best-effort) to ${SAFETY_SNAP} and restoring ${RESTORE_BACKUP}..."
  run_backup_as_data_owner backup --best-effort --data-dir "${DATA_DIR}" --out-dir "${SAFETY_SNAP}"
  python3 "${BACKUP_HELPER}" restore --backup-dir "${RESTORE_BACKUP}" --data-dir "${DATA_DIR}"
else
  log "Step 2/3: Keeping live ${DATA_DIR} intact (zero data loss; 100% Python compatible)"
fi

log "Step 3/3: Unmasking and starting ${PY_SERVICE} and verifying /api/health..."
# Audit P1-6: cutover masks gridtrader.service; unmask before enable/start so rollback ALWAYS succeeds.
${SUDO} systemctl unmask "${PY_SERVICE}" >/dev/null 2>&1 || true
if [[ "${NO_ENABLE}" -eq 0 ]]; then
  if ! ${SUDO} systemctl disable "${CPP_SERVICE}" >/dev/null 2>&1; then
    log "  WARN: failed to disable ${CPP_SERVICE}"
  fi
  if ! ${SUDO} systemctl enable "${PY_SERVICE}" >/dev/null 2>&1; then
    log "  WARN: failed to enable ${PY_SERVICE}"
  fi
fi
${SUDO} systemctl start "${PY_SERVICE}"

DEADLINE=$(( $(date +%s) + HEALTH_TIMEOUT ))
while [[ "$(date +%s)" -le "${DEADLINE}" ]]; do
  if probe_health; then
    CPP_STOPPED=0
    log "ROLLBACK SUCCEEDED: ${PY_SERVICE} is active and healthy on http://${HOST}:${PORT}"
    exit 0
  fi
  sleep 1
done

${SUDO} journalctl -u "${PY_SERVICE}" -n 40 --no-pager >&2 || true
err "${PY_SERVICE} failed /api/health within ${HEALTH_TIMEOUT}s"
exit 1
