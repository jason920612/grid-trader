"""Encrypted external secrets store so broker/Telegram credentials are NEVER stored in plaintext SQLite.

Priority order when loading each secret field:
1. Environment variable override (e.g., GRIDTRADER_SHIOAJI_API_KEY)
2. Encrypted local file (<data_dir>/.gridtrader_secrets.enc) authenticated with HMAC-SHA256-CTR
   using a 32-byte key stored in <data_dir>/.gridtrader_secret.key (0600 permissions on POSIX).
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import json
import logging
import os
import secrets
import threading
from pathlib import Path
from typing import Optional

logger = logging.getLogger(__name__)

GLOBAL_SECRET_FIELDS: tuple[str, ...] = ("telegram_bot_token",)

BROKER_SECRET_FIELDS: tuple[str, ...] = (
    "shioaji_api_key",
    "shioaji_secret_key",
    "shioaji_ca_path",
    "shioaji_ca_password",
    "shioaji_person_id",
)

SECRET_FIELDS: tuple[str, ...] = BROKER_SECRET_FIELDS + GLOBAL_SECRET_FIELDS

VALID_SCOPES: tuple[str, ...] = (
    "global",
    "paper",
    "shioaji_sim",
    "shioaji_live",
    "ibkr",
    "paper_tw",
    "shioaji_tw_sim",
    "shioaji_tw_live",
)

ENV_MAP: dict[str, str] = {
    "shioaji_api_key": "GRIDTRADER_SHIOAJI_API_KEY",
    "shioaji_secret_key": "GRIDTRADER_SHIOAJI_SECRET_KEY",
    "shioaji_ca_path": "GRIDTRADER_SHIOAJI_CA_PATH",
    "shioaji_ca_password": "GRIDTRADER_SHIOAJI_CA_PASSWORD",
    "shioaji_person_id": "GRIDTRADER_SHIOAJI_PERSON_ID",
    "telegram_bot_token": "GRIDTRADER_TELEGRAM_BOT_TOKEN",
}

_SCOPED_SUFFIX_MAP: dict[str, str] = {
    "shioaji_api_key": "API_KEY",
    "shioaji_secret_key": "SECRET_KEY",
    "shioaji_ca_path": "CA_PATH",
    "shioaji_ca_password": "CA_PASSWORD",
    "shioaji_person_id": "PERSON_ID",
}


def _storage_key(field: str, scope: str = "global") -> str:
    if field in GLOBAL_SECRET_FIELDS or scope == "global":
        return field
    return f"{scope}:{field}"


def _is_valid_storage_key(key: str) -> bool:
    if key in SECRET_FIELDS:
        return True
    if ":" in key:
        sc, fld = key.split(":", 1)
        return sc in VALID_SCOPES and fld in BROKER_SECRET_FIELDS
    return False


def _scoped_env_override(field: str, scope: str = "global") -> Optional[str]:
    """Highest-priority env override: global env for global secrets, or strictly scoped GRIDTRADER_{SCOPE}_{FIELD}."""
    if field in GLOBAL_SECRET_FIELDS:
        v = os.environ.get(ENV_MAP[field])
        return v.strip() if v is not None and v.strip() != "" else None
    if scope != "global" and field in _SCOPED_SUFFIX_MAP:
        scoped_name = f"GRIDTRADER_{scope.upper()}_{_SCOPED_SUFFIX_MAP[field]}"
        sv = os.environ.get(scoped_name)
        if sv is not None and sv.strip() != "":
            return sv.strip()
    return None


def _legacy_unscoped_env_override(
    field: str,
    scope: str = "global",
    legacy_fallback_mode: Optional[str] = None,
) -> Optional[str]:
    """P1-2: Legacy unscoped GRIDTRADER_SHIOAJI_* env vars apply ONLY to `global` or `legacy_fallback_mode`
    (never leaking across accounts or overriding a scoped stored credential in shioaji_live / shioaji_sim!).
    """
    if field not in BROKER_SECRET_FIELDS:
        return None
    if scope == "ibkr":
        return None
    allowed = (
        scope == "global"
        or (legacy_fallback_mode is not None and legacy_fallback_mode == scope)
        or (legacy_fallback_mode is None and scope == "paper")
    )
    if not allowed:
        return None
    v = os.environ.get(ENV_MAP[field])
    return v.strip() if v is not None and v.strip() != "" else None


def _env_override(
    field: str,
    scope: str = "global",
    legacy_fallback_mode: Optional[str] = None,
) -> Optional[str]:
    sv = _scoped_env_override(field, scope)
    if sv is not None:
        return sv
    return _legacy_unscoped_env_override(field, scope, legacy_fallback_mode)


def _derive_subkeys(master_key: bytes) -> tuple[bytes, bytes]:
    enc_key = hmac.new(master_key, b"gridtrader-secrets-enc-v1", hashlib.sha256).digest()
    mac_key = hmac.new(master_key, b"gridtrader-secrets-mac-v1", hashlib.sha256).digest()
    return enc_key, mac_key


def _keystream(enc_key: bytes, nonce: bytes, length: int) -> bytes:
    out = bytearray()
    counter = 0
    while len(out) < length:
        block = hmac.new(
            enc_key,
            nonce + counter.to_bytes(8, "big"),
            hashlib.sha256,
        ).digest()
        out.extend(block)
        counter += 1
    return bytes(out[:length])


def _encrypt_bytes(master_key: bytes, plaintext: bytes) -> bytes:
    enc_key, mac_key = _derive_subkeys(master_key)
    nonce = secrets.token_bytes(16)
    ks = _keystream(enc_key, nonce, len(plaintext))
    ciphertext = bytes(a ^ b for a, b in zip(plaintext, ks))
    tag = hmac.new(mac_key, b"v1" + nonce + ciphertext, hashlib.sha256).digest()
    return b"v1" + nonce + tag + ciphertext


def _decrypt_bytes(master_key: bytes, blob: bytes) -> bytes:
    if len(blob) < 2 + 16 + 32 or blob[:2] != b"v1":
        raise ValueError("Invalid encrypted secrets envelope")
    enc_key, mac_key = _derive_subkeys(master_key)
    nonce = blob[2:18]
    tag = blob[18:50]
    ciphertext = blob[50:]
    expected_tag = hmac.new(mac_key, b"v1" + nonce + ciphertext, hashlib.sha256).digest()
    if not hmac.compare_digest(tag, expected_tag):
        raise ValueError("Secrets integrity check (HMAC) failed")
    ks = _keystream(enc_key, nonce, len(ciphertext))
    return bytes(a ^ b for a, b in zip(ciphertext, ks))


def _chmod_owner_only(path: Path) -> None:
    try:
        if os.name != "nt":
            os.chmod(path, 0o600)
    except Exception:
        pass


class SecretsDecryptError(RuntimeError):
    """Raised when the encrypted secrets store cannot be decrypted (e.g. wrong GRIDTRADER_MASTER_KEY)."""


class SecretsStore:
    """Thread-safe encrypted key-value store for sensitive settings fields outside SQLite."""

    def __init__(self, data_dir: Path, in_memory: bool = False) -> None:
        self.data_dir = Path(data_dir)
        self.in_memory = in_memory
        self._lock = threading.RLock()
        self._mem_secrets: dict[str, str] = {}
        self._last_decrypt_failed: bool = False
        self.key_path = self.data_dir / ".gridtrader_secret.key"
        self.enc_path = self.data_dir / ".gridtrader_secrets.enc"

    @property
    def last_decrypt_failed(self) -> bool:
        return self._last_decrypt_failed

    def _get_or_create_key(self) -> bytes:
        env_key = (os.environ.get("GRIDTRADER_MASTER_KEY") or "").strip()
        if env_key:
            return hashlib.sha256(env_key.encode("utf-8")).digest()
        self.data_dir.mkdir(parents=True, exist_ok=True)
        if self.key_path.exists():
            raw = self.key_path.read_text(encoding="utf-8").strip()
            return base64.urlsafe_b64decode(raw.encode("ascii"))
        key = secrets.token_bytes(32)
        self.key_path.write_text(
            base64.urlsafe_b64encode(key).decode("ascii"),
            encoding="utf-8",
        )
        _chmod_owner_only(self.key_path)
        return key

    def _load_stored_strict(self) -> dict[str, str]:
        if self.in_memory:
            self._last_decrypt_failed = False
            return dict(self._mem_secrets)
        if not self.enc_path.exists():
            self._last_decrypt_failed = False
            return {}
        try:
            key = self._get_or_create_key()
            raw = base64.b64decode(self.enc_path.read_bytes())
            pt = _decrypt_bytes(key, raw)
            parsed = json.loads(pt.decode("utf-8"))
            if not isinstance(parsed, dict):
                raise SecretsDecryptError("Decrypted secrets payload is not a JSON object")
            self._last_decrypt_failed = False
            return {str(k): str(v or "") for k, v in parsed.items() if _is_valid_storage_key(str(k))}
        except Exception as exc:
            self._last_decrypt_failed = True
            logger.exception("Failed to decrypt external secrets store at %s", self.enc_path)
            raise SecretsDecryptError(f"無法解密密鑰檔 {self.enc_path}: {exc}") from exc

    def _load_stored(self) -> dict[str, str]:
        try:
            return self._load_stored_strict()
        except SecretsDecryptError:
            return {}

    def has_legacy_unscoped_broker_secrets(self) -> bool:
        """True if pre-v2 unscoped Shioaji credentials exist in the encrypted file."""
        with self._lock:
            stored = self._load_stored()
            return any(bool((stored.get(f) or "").strip()) for f in BROKER_SECRET_FIELDS)

    @staticmethod
    def has_legacy_unscoped_env_broker_secrets() -> bool:
        """P2-5: True if pre-v2 unscoped GRIDTRADER_SHIOAJI_* env vars are set in the process environment."""
        return any(bool((os.environ.get(ENV_MAP[f]) or "").strip()) for f in BROKER_SECRET_FIELDS)

    def load_all(
        self,
        scope: str = "global",
        legacy_fallback_mode: Optional[str] = None,
    ) -> dict[str, str]:
        sc = scope if scope in VALID_SCOPES else "global"
        with self._lock:
            stored = self._load_stored()
            out: dict[str, str] = {}
            for f in SECRET_FIELDS:
                # 1) Strict scoped env var (or global env var for telegram_bot_token)
                scoped_env = _scoped_env_override(f, sc)
                if scoped_env is not None:
                    out[f] = scoped_env
                    continue
                # 2) Explicit scoped stored key ALWAYS beats legacy unscoped env/file fallbacks!
                skey = _storage_key(f, sc)
                if skey in stored:
                    out[f] = stored.get(skey, "")
                    continue
                # 3) Legacy unscoped env var (ONLY for legacy_fallback_mode / global; NEVER leaks into Live!)
                legacy_env = _legacy_unscoped_env_override(f, sc, legacy_fallback_mode)
                if legacy_env is not None:
                    out[f] = legacy_env
                    continue
                # 4) Legacy unscoped file key (ONLY for legacy_fallback_mode)
                if (
                    sc != "global"
                    and f in BROKER_SECRET_FIELDS
                    and legacy_fallback_mode == sc
                    and f in stored
                ):
                    out[f] = stored.get(f, "")
                else:
                    out[f] = ""
            return out

    def save_all(self, values: dict[str, str], scope: str = "global") -> None:
        sc = scope if scope in VALID_SCOPES else "global"
        with self._lock:
            # P1-19: Refuse overwriting an existing unreadable secrets store (prevents wiping creds on bad master key!)
            existing: dict[str, str] = {}
            if not self.in_memory and self.enc_path.exists():
                existing = self._load_stored_strict()
            elif self.in_memory:
                existing = dict(self._mem_secrets)
            merged = dict(existing)
            for f in SECRET_FIELDS:
                if f in values:
                    merged[_storage_key(f, sc)] = str(values.get(f) or "")
            self._write_clean(merged)

    def save_changed(
        self,
        candidate_values: dict[str, str],
        scope: str = "global",
        legacy_fallback_mode: Optional[str] = None,
    ) -> bool:
        """P1-19 / P1-2 / P1-3 / P2-1:
        - Persist ONLY fields actually passed in `candidate_values` that changed vs effective stored value.
        - Preserves all other accounts' secrets AND untouched global secrets!
        - Explicit empty string (`""`) writes an explicit empty scoped key when clearing a legacy fallback!
        - NEVER clobbers an unreadable encrypted store on decrypt failure!
        """
        sc = scope if scope in VALID_SCOPES else "global"
        with self._lock:
            if not self.in_memory and self.enc_path.exists():
                try:
                    existing = self._load_stored_strict()
                except SecretsDecryptError:
                    attempting_secret_write = any(
                        (f in candidate_values)
                        and bool((candidate_values.get(f) or "").strip())
                        and (candidate_values.get(f) or "").strip()
                        != (_env_override(f, sc, legacy_fallback_mode) or "")
                        for f in SECRET_FIELDS
                    )
                    if attempting_secret_write:
                        raise SecretsDecryptError(
                            "無法解密現有密鑰檔，已拒絕覆寫以免遺失憑證；請先確認 GRIDTRADER_MASTER_KEY 正確"
                        )
                    return False
            else:
                existing = dict(self._mem_secrets) if self.in_memory else {}

            merged = dict(existing)
            dirty = False
            for f in SECRET_FIELDS:
                if f not in candidate_values:
                    continue
                cand = str(candidate_values.get(f) or "")
                skey = _storage_key(f, sc)
                scoped_env = _scoped_env_override(f, sc) or ""
                if scoped_env and cand == scoped_env:
                    continue
                legacy_env = _legacy_unscoped_env_override(f, sc, legacy_fallback_mode) or ""
                # Never serialize an env-var-supplied legacy secret into the encrypted file on disk!
                if legacy_env and skey not in merged and cand == legacy_env:
                    continue
                if skey in merged:
                    if cand != merged.get(skey, ""):
                        merged[skey] = cand
                        dirty = True
                else:
                    # P2-1: Clearing a legacy fallback credential MUST write explicit empty scoped key `""`!
                    has_legacy_val = (
                        sc != "global"
                        and f in BROKER_SECRET_FIELDS
                        and legacy_fallback_mode == sc
                        and (bool(merged.get(f, "")) or bool(legacy_env))
                    )
                    if cand != "" or has_legacy_val:
                        merged[skey] = cand
                        dirty = True
            if not dirty:
                return False
            self._write_clean(merged)
            return True

    def copy_broker_secrets(
        self,
        source_scope: str,
        target_scope: str,
        *,
        legacy_fallback_mode: Optional[str] = None,
    ) -> list[str]:
        """Copy non-empty Shioaji broker secret fields from `source_scope` to `target_scope`.

        Callers MUST enforce environment parity (e.g. sim->sim or live->live; NEVER crossing sim<->live!).
        Returns the list of copied field names (never returns secret values).
        """
        src = source_scope if source_scope in VALID_SCOPES else ""
        tgt = target_scope if target_scope in VALID_SCOPES else ""
        if not src or not tgt or src == tgt or src == "global" or tgt == "global":
            raise ValueError(f"不允許的憑證複製範圍：{source_scope} -> {target_scope}")
        with self._lock:
            src_vals = self.load_all(scope=src, legacy_fallback_mode=legacy_fallback_mode)
            to_copy = {
                f: src_vals[f]
                for f in BROKER_SECRET_FIELDS
                if bool((src_vals.get(f) or "").strip())
            }
            if not to_copy:
                return []
            self.save_changed(
                to_copy,
                scope=tgt,
                legacy_fallback_mode=legacy_fallback_mode,
            )
            return list(to_copy.keys())

    def _write_clean(self, clean: dict[str, str]) -> None:
        if self.in_memory:
            self._mem_secrets = dict(clean)
            self._last_decrypt_failed = False
            return
        self.data_dir.mkdir(parents=True, exist_ok=True)
        key = self._get_or_create_key()
        pt = json.dumps(clean, ensure_ascii=False).encode("utf-8")
        blob = base64.b64encode(_encrypt_bytes(key, pt))
        tmp = self.enc_path.with_suffix(".enc.tmp")
        tmp.write_bytes(blob)
        _chmod_owner_only(tmp)
        os.replace(tmp, self.enc_path)
        _chmod_owner_only(self.enc_path)
        self._last_decrypt_failed = False
