#!/usr/bin/env bash
# Creates the ultra-thin Python virtual environment for GridTrader Route C's dual
# Shioaji broker sidecars (installing ONLY shioaji==1.8.0; no FastAPI/uvicorn/httpx).
set -euo pipefail

VENV_DIR="/home/trader/grid-trader-cpp/sidecar_venv"
PYTHON_BIN="${PYTHON_BIN:-python3}"
SHIOAJI_VERSION="1.8.0"
SIDECAR_SCRIPT="/home/trader/grid-trader-cpp/broker_sidecar/sidecar.py"
DRY_RUN=0

usage() {
  cat <<'EOF'
Usage: setup_sidecar_venv.sh [options]
  --venv-dir DIR          Target virtualenv path (default: /home/trader/grid-trader-cpp/sidecar_venv)
  --python PATH           Base Python 3.10+ interpreter (default: python3)
  --shioaji-version VER   Pinned Shioaji version (default: 1.8.0)
  --sidecar-script PATH   Optional sidecar.py path to py_compile verify
  --dry-run               Print planned commands without modifying anything
  -h, --help              Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --venv-dir) VENV_DIR="$2"; shift 2 ;;
    --python) PYTHON_BIN="$2"; shift 2 ;;
    --shioaji-version) SHIOAJI_VERSION="$2"; shift 2 ;;
    --sidecar-script) SIDECAR_SCRIPT="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

echo "[setup_sidecar_venv] base python     : ${PYTHON_BIN}"
echo "[setup_sidecar_venv] target venv     : ${VENV_DIR}"
echo "[setup_sidecar_venv] shioaji version : ${SHIOAJI_VERSION}"

if ! command -v "${PYTHON_BIN}" >/dev/null 2>&1; then
  echo "ERROR: base python not found: ${PYTHON_BIN}" >&2
  exit 1
fi

"${PYTHON_BIN}" -c 'import sys; assert sys.version_info >= (3, 10), f"Python 3.10+ required, got {sys.version}"'

if [[ "${DRY_RUN}" -eq 1 ]]; then
  echo "[DRY-RUN] would run: ${PYTHON_BIN} -m venv ${VENV_DIR}"
  echo "[DRY-RUN] would run: ${VENV_DIR}/bin/pip install --upgrade pip && ${VENV_DIR}/bin/pip install shioaji==${SHIOAJI_VERSION}"
  exit 0
fi

mkdir -p "$(dirname "${VENV_DIR}")"
if [[ ! -x "${VENV_DIR}/bin/python" ]]; then
  "${PYTHON_BIN}" -m venv "${VENV_DIR}"
fi

"${VENV_DIR}/bin/pip" install --disable-pip-version-check --upgrade pip
"${VENV_DIR}/bin/pip" install --disable-pip-version-check "shioaji==${SHIOAJI_VERSION}"

INSTALLED_VER="$("${VENV_DIR}/bin/python" -c 'import shioaji; print(shioaji.__version__)')"
echo "[setup_sidecar_venv] verified shioaji==${INSTALLED_VER}"
if [[ "${INSTALLED_VER}" != "${SHIOAJI_VERSION}" ]]; then
  echo "ERROR: expected shioaji==${SHIOAJI_VERSION}, got ${INSTALLED_VER}" >&2
  exit 1
fi

if [[ -f "${SIDECAR_SCRIPT}" ]]; then
  "${VENV_DIR}/bin/python" -m py_compile "${SIDECAR_SCRIPT}"
  echo "[setup_sidecar_venv] py_compile OK: ${SIDECAR_SCRIPT}"
fi

echo "[setup_sidecar_venv] READY: ${VENV_DIR}/bin/python"
