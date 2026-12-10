#!/usr/bin/env python3
"""Atomic SQLite + encrypted secrets backup/restore helper for GridTrader C++20 cutover.

Uses Python's built-in sqlite3.Connection.backup() API (SQLite Online Backup C API),
so it works on minimal Linux hosts without the `sqlite3` CLI installed, handles WAL
files cleanly, verifies `manifest.json` SHA-256 + `PRAGMA integrity_check` on every
database, holds an exclusive non-blocking `.gridtrader.lock` during restore, commits
restores via two-phase staging + fsync, enforces strict 0700/0600 permissions,
preserves data_dir uid/gid ownership on restore, and NEVER prints or logs secrets.
"""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
import shutil
import signal
import sqlite3
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Iterator
from urllib.parse import quote

try:
    import fcntl
except ImportError:  # Windows
    fcntl = None  # type: ignore[assignment]

DB_SUFFIXES = (".db", ".sqlite3")
SECRET_FILES = (".gridtrader_secret.key", ".gridtrader_secrets.enc")
LOCK_FILENAME = ".gridtrader.lock"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def fsync_file(path: Path) -> None:
    if os.name == "posix":
        fd = os.open(str(path), os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    else:
        with path.open("r+b") as f:
            f.flush()
            os.fsync(f.fileno())


def fsync_dir(path: Path) -> None:
    if os.name != "posix":
        return
    flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
    fd = os.open(str(path), flags)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def sqlite_ro_uri(path: Path) -> str:
    """Build a properly percent-encoded SQLite read-only file: URI (D10-P2-4: safe for '%', '?', '#')."""
    resolved = path.resolve()
    if os.name == "nt":
        return f"file:///{quote(resolved.as_posix(), safe='/:')}?mode=ro"
    return f"file:{quote(str(resolved), safe='/')}?mode=ro"


def verify_sqlite_integrity(path: Path) -> None:
    conn = sqlite3.connect(sqlite_ro_uri(path), uri=True, timeout=15.0)
    try:
        rows = conn.execute("PRAGMA integrity_check;").fetchall()
    finally:
        conn.close()
    if rows != [("ok",)]:
        raise RuntimeError(f"PRAGMA integrity_check failed for {path}: {rows!r}")


def maybe_chown_to_dir(path: Path, ref_dir: Path) -> None:
    if os.name == "posix" and os.geteuid() == 0:
        st = ref_dir.stat()
        os.chown(path, st.st_uid, st.st_gid)


@contextmanager
def acquire_data_dir_lock(data_dir: Path) -> Iterator[None]:
    """V-P1-12: acquire non-blocking exclusive flock on .gridtrader.lock before mutating data_dir."""
    if os.name != "posix" or fcntl is None:
        yield
        return
    lock_path = data_dir / LOCK_FILENAME
    fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        os.chmod(lock_path, 0o600)
        maybe_chown_to_dir(lock_path, data_dir)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            raise RuntimeError(
                f"Refusing restore: {data_dir} is locked by an active GridTrader process ({LOCK_FILENAME})"
            ) from exc
        try:
            yield
        finally:
            try:
                fcntl.flock(fd, fcntl.LOCK_UN)
            except OSError:
                pass
    finally:
        os.close(fd)


def _fixup_new_sidecars(src: Path, pre_existing: set[str]) -> None:
    """V-P1-7: repair permissions/ownership on any -wal/-shm sidecars materialized during backup()."""
    for suffix in ("-wal", "-shm"):
        if suffix in pre_existing:
            continue
        sc = src.parent / f"{src.name}{suffix}"
        if sc.exists():
            try:
                os.chmod(sc, 0o600)
                maybe_chown_to_dir(sc, src.parent)
            except OSError:
                pass


def _run_sqlite_backup(src_conn: sqlite3.Connection, dst_tmp: Path) -> None:
    dst_conn = sqlite3.connect(str(dst_tmp), timeout=15.0)
    try:
        src_conn.backup(dst_conn)
        dst_conn.commit()
    finally:
        dst_conn.close()


@contextmanager
def defer_termination_signals() -> Iterator[None]:
    """D10-P2-4: defer SIGINT/SIGTERM/SIGHUP across Phase 2 atomic replace window so restore cannot half-commit."""
    handled: list[int] = [signal.SIGINT]
    for sig_name in ("SIGTERM", "SIGHUP"):
        sig = getattr(signal, sig_name, None)
        if sig is not None:
            handled.append(sig)
    prev: dict[int, object] = {}
    deferred: list[int] = []

    def _defer(signum: int, _frame: object) -> None:
        if not deferred:
            deferred.append(signum)

    for sig in handled:
        try:
            prev[sig] = signal.getsignal(sig)
            signal.signal(sig, _defer)
        except (ValueError, OSError):
            pass
    try:
        yield
    finally:
        for sig, old in prev.items():
            try:
                signal.signal(sig, old)  # type: ignore[arg-type]
            except (ValueError, OSError):
                pass
        if deferred:
            try:
                os.kill(os.getpid(), deferred[0])
            except OSError:
                pass


def sqlite_stage_copy(src: Path, dst_tmp: Path, *, allow_rw_fallback: bool = False) -> None:
    """Copy a SQLite database into an existing private temp file, verify integrity, chmod 0600, and fsync."""
    # V-P1-7: snapshot existing sidecars BEFORE opening src so lazy -shm creation during backup() is always tracked.
    pre_existing = {s for s in ("-wal", "-shm") if (src.parent / f"{src.name}{s}").exists()}
    try:
        ro_conn: sqlite3.Connection | None = None
        try:
            ro_conn = sqlite3.connect(sqlite_ro_uri(src), uri=True, timeout=15.0)
            _run_sqlite_backup(ro_conn, dst_tmp)
        except sqlite3.OperationalError:
            if ro_conn is not None:
                ro_conn.close()
                ro_conn = None
            if not allow_rw_fallback:
                raise
            rw_conn = sqlite3.connect(str(src), timeout=15.0)
            try:
                _run_sqlite_backup(rw_conn, dst_tmp)
            finally:
                rw_conn.close()
        finally:
            if ro_conn is not None:
                ro_conn.close()
    finally:
        _fixup_new_sidecars(src, pre_existing)
    verify_sqlite_integrity(dst_tmp)
    os.chmod(dst_tmp, 0o600)
    fsync_file(dst_tmp)


def sqlite_online_copy(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{dst.name}.", suffix=".tmp", dir=str(dst.parent))
    os.close(fd)
    tmp_path = Path(tmp_name)
    try:
        sqlite_stage_copy(src, tmp_path, allow_rw_fallback=True)
        os.replace(tmp_path, dst)
        fsync_dir(dst.parent)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink(missing_ok=True)
        raise


def copy_file_private(src: Path, dst: Path) -> None:
    """Copy file bytes without copying loose source permission bits (uses copyfile, never copy2)."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{dst.name}.", suffix=".tmp", dir=str(dst.parent))
    os.close(fd)
    tmp_path = Path(tmp_name)
    try:
        os.chmod(tmp_path, 0o600)
        shutil.copyfile(src, tmp_path)
        os.chmod(tmp_path, 0o600)
        fsync_file(tmp_path)
        os.replace(tmp_path, dst)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def iter_db_files(directory: Path) -> list[Path]:
    out: list[Path] = []
    for entry in sorted(directory.iterdir()):
        if not entry.is_file():
            continue
        if entry.name.endswith(DB_SUFFIXES):
            out.append(entry)
    return out


def _safe_basename(name: str) -> bool:
    return bool(name) and "/" not in name and "\\" not in name and name not in (".", "..")


def verify_backup_dir(backup_dir: Path, *, allow_no_manifest: bool = False) -> tuple[list[Path], list[Path]]:
    """V-P1-12: verify manifest.json, DB SHA-256 digests, PRAGMA integrity_check, and secret file pairing."""
    if not backup_dir.is_dir():
        raise RuntimeError(f"backup dir does not exist: {backup_dir}")

    manifest_path = backup_dir / "manifest.json"
    if not manifest_path.is_file():
        if not allow_no_manifest:
            raise RuntimeError(
                f"manifest.json is missing in {backup_dir}; refusing unverified restore "
                "(pass --allow-no-manifest only for emergency legacy snapshots)"
            )
        dbs = iter_db_files(backup_dir)
        if not dbs:
            raise RuntimeError(f"no SQLite databases in backup dir: {backup_dir}")
        for db in dbs:
            verify_sqlite_integrity(db)
        secs = [backup_dir / s for s in SECRET_FILES if (backup_dir / s).is_file()]
        return dbs, secs

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        raise RuntimeError(f"manifest.json is unreadable or corrupt in {backup_dir}: {exc}") from exc
    if not isinstance(manifest, dict):
        raise RuntimeError(f"manifest.json must be a JSON object in {backup_dir}")

    raw_dbs = manifest.get("databases")
    if not isinstance(raw_dbs, list) or not raw_dbs:
        raise RuntimeError(f"manifest.json declares no databases in {backup_dir}")

    verified_dbs: list[Path] = []
    seen_db_names: set[str] = set()
    for entry in raw_dbs:
        if not isinstance(entry, dict):
            raise RuntimeError(f"invalid database entry in manifest.json: {entry!r}")
        name = entry.get("name")
        expected_sha = entry.get("sha256")
        if not isinstance(name, str) or not _safe_basename(name) or not name.endswith(DB_SUFFIXES):
            raise RuntimeError(f"invalid database name in manifest.json: {name!r}")
        if not isinstance(expected_sha, str) or len(expected_sha) != 64:
            raise RuntimeError(f"missing/invalid sha256 for {name} in manifest.json")
        db_path = backup_dir / name
        if not db_path.is_file():
            raise RuntimeError(f"backup incomplete: declared database missing: {name}")
        actual_sha = sha256_file(db_path)
        if actual_sha != expected_sha:
            raise RuntimeError(f"SHA-256 mismatch for {name}: expected {expected_sha}, got {actual_sha}")
        verify_sqlite_integrity(db_path)
        verified_dbs.append(db_path)
        seen_db_names.add(name)

    raw_secs = manifest.get("secrets_present", [])
    if not isinstance(raw_secs, list):
        raise RuntimeError(f"invalid secrets_present in manifest.json in {backup_dir}")
    verified_secs: list[Path] = []
    seen_sec_names: set[str] = set()
    for entry in raw_secs:
        if not isinstance(entry, dict):
            raise RuntimeError(f"invalid secret entry in manifest.json: {entry!r}")
        name = entry.get("name")
        if not isinstance(name, str) or name not in SECRET_FILES:
            raise RuntimeError(f"invalid secret file name in manifest.json: {name!r}")
        sec_path = backup_dir / name
        if not sec_path.is_file():
            raise RuntimeError(f"backup incomplete: declared secret file missing: {name}")
        expected_bytes = entry.get("bytes")
        if isinstance(expected_bytes, int) and sec_path.stat().st_size != expected_bytes:
            raise RuntimeError(
                f"size mismatch for secret file {name}: expected {expected_bytes}, got {sec_path.stat().st_size}"
            )
        verified_secs.append(sec_path)
        seen_sec_names.add(name)

    # Guard against partial secret files present on disk that were not declared in manifest
    for sec_name in SECRET_FILES:
        if (backup_dir / sec_name).is_file() and sec_name not in seen_sec_names:
            raise RuntimeError(f"undeclared secret file present in backup dir: {sec_name}")

    return verified_dbs, verified_secs


def do_backup(data_dir: Path, out_dir: Path, best_effort: bool = False) -> int:
    if not data_dir.is_dir():
        print(f"ERROR: data dir does not exist: {data_dir}", file=sys.stderr)
        return 2
    db_files = iter_db_files(data_dir)
    if not db_files and not best_effort:
        print(f"ERROR: no SQLite databases (*.db / *.sqlite3) found in {data_dir}", file=sys.stderr)
        return 2

    os.umask(0o077)
    out_dir.mkdir(parents=True, exist_ok=False)
    os.chmod(out_dir, 0o700)

    try:
        manifest: dict[str, object] = {
            "created_at_utc": datetime.now(timezone.utc).isoformat(),
            "source_data_dir": str(data_dir.resolve()),
            "best_effort": best_effort,
            "databases": [],
            "secrets_present": [],
        }
        dbs_meta: list[dict[str, object]] = []
        secrets_meta: list[dict[str, object]] = []

        for db in db_files:
            dst = out_dir / db.name
            try:
                sqlite_online_copy(db, dst)
                status = "ok"
            except Exception as exc:
                if not best_effort:
                    raise
                copy_file_private(db, dst)
                for suffix in ("-wal", "-shm", "-journal"):
                    sc = data_dir / f"{db.name}{suffix}"
                    if sc.is_file():
                        copy_file_private(sc, out_dir / sc.name)
                status = f"raw_copy_fallback:{type(exc).__name__}"
            dbs_meta.append(
                {
                    "name": db.name,
                    "bytes": dst.stat().st_size,
                    "sha256": sha256_file(dst),
                    "integrity_check": status,
                }
            )

        for sec_name in SECRET_FILES:
            src = data_dir / sec_name
            if src.is_file():
                dst = out_dir / sec_name
                copy_file_private(src, dst)
                # Never log or hash secret material; record only existence and size.
                secrets_meta.append({"name": sec_name, "bytes": dst.stat().st_size, "mode": "0600"})

        manifest["databases"] = dbs_meta
        manifest["secrets_present"] = secrets_meta
        manifest_path = out_dir / "manifest.json"
        fd, tmp_manifest = tempfile.mkstemp(prefix=".manifest.json.", suffix=".tmp", dir=str(out_dir))
        os.close(fd)
        tmp_manifest_path = Path(tmp_manifest)
        try:
            os.chmod(tmp_manifest_path, 0o600)
            tmp_manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            os.chmod(tmp_manifest_path, 0o600)
            fsync_file(tmp_manifest_path)
            os.replace(tmp_manifest_path, manifest_path)
        except Exception:
            tmp_manifest_path.unlink(missing_ok=True)
            raise
        fsync_dir(out_dir)

        print(
            json.dumps(
                {
                    "event": "backup_ok",
                    "out_dir": str(out_dir),
                    "database_count": len(dbs_meta),
                    "secret_file_count": len(secrets_meta),
                    "best_effort": best_effort,
                }
            )
        )
        return 0
    except Exception:
        shutil.rmtree(out_dir, ignore_errors=True)
        raise


def do_verify(backup_dir: Path, allow_no_manifest: bool = False) -> int:
    dbs, secs = verify_backup_dir(backup_dir, allow_no_manifest=allow_no_manifest)
    print(
        json.dumps(
            {
                "event": "verify_ok",
                "backup_dir": str(backup_dir),
                "database_count": len(dbs),
                "secret_file_count": len(secs),
            }
        )
    )
    return 0


def do_restore(backup_dir: Path, data_dir: Path, allow_no_manifest: bool = False) -> int:
    if not backup_dir.is_dir():
        print(f"ERROR: backup dir does not exist: {backup_dir}", file=sys.stderr)
        return 2
    if not data_dir.is_dir():
        print(f"ERROR: data dir does not exist: {data_dir}", file=sys.stderr)
        return 2

    os.umask(0o077)
    with acquire_data_dir_lock(data_dir):
        # Validate manifest.json, SHA-256 digests, integrity_check, and secret pairing BEFORE staging anything.
        db_files, sec_files = verify_backup_dir(backup_dir, allow_no_manifest=allow_no_manifest)

        # Phase 1: stage ALL DBs and secrets inside data_dir (same filesystem), verify, chmod 0600, chown, fsync.
        staged_dbs: list[tuple[Path, Path]] = []
        staged_secs: list[tuple[Path, Path]] = []
        all_staged: list[Path] = []
        try:
            for db in db_files:
                fd, tmp_name = tempfile.mkstemp(prefix=f".{db.name}.restore.", suffix=".tmp", dir=str(data_dir))
                os.close(fd)
                tmp_path = Path(tmp_name)
                all_staged.append(tmp_path)
                sqlite_stage_copy(db, tmp_path, allow_rw_fallback=False)
                maybe_chown_to_dir(tmp_path, data_dir)
                staged_dbs.append((tmp_path, data_dir / db.name))

            for sec in sec_files:
                fd, tmp_name = tempfile.mkstemp(prefix=f".{sec.name}.restore.", suffix=".tmp", dir=str(data_dir))
                os.close(fd)
                tmp_path = Path(tmp_name)
                all_staged.append(tmp_path)
                os.chmod(tmp_path, 0o600)
                shutil.copyfile(sec, tmp_path)
                os.chmod(tmp_path, 0o600)
                maybe_chown_to_dir(tmp_path, data_dir)
                fsync_file(tmp_path)
                staged_secs.append((tmp_path, data_dir / sec.name))
        except Exception:
            for tmp_path in all_staged:
                tmp_path.unlink(missing_ok=True)
            raise

        # Phase 2: commit all verified, fsynced staged files in one minimal signal-shielded window, then fsync data_dir.
        with defer_termination_signals():
            for tmp_path, target in staged_dbs:
                for suffix in ("-wal", "-shm", "-journal"):
                    sidecar = data_dir / f"{target.name}{suffix}"
                    if sidecar.exists():
                        sidecar.unlink()
                os.replace(tmp_path, target)

            for tmp_path, dst in staged_secs:
                os.replace(tmp_path, dst)

            fsync_dir(data_dir)

    print(
        json.dumps(
            {
                "event": "restore_ok",
                "backup_dir": str(backup_dir),
                "data_dir": str(data_dir),
                "database_count": len(staged_dbs),
                "secret_file_count": len(staged_secs),
            }
        )
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Atomic SQLite + secrets backup/restore for GridTrader")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_bak = sub.add_parser("backup", help="Create an atomic verified backup of data_dir")
    p_bak.add_argument("--data-dir", required=True, type=Path)
    p_bak.add_argument("--out-dir", required=True, type=Path)
    p_bak.add_argument("--best-effort", action="store_true", help="Fallback to raw copy if a live DB is corrupt")

    p_ver = sub.add_parser("verify", help="Verify manifest.json, SHA-256 digests, and SQLite integrity (read-only)")
    p_ver.add_argument("--backup-dir", required=True, type=Path)
    p_ver.add_argument("--allow-no-manifest", action="store_true", help="Allow legacy backup without manifest.json")

    p_res = sub.add_parser("restore", help="Verify and atomically restore a backup into data_dir")
    p_res.add_argument("--backup-dir", required=True, type=Path)
    p_res.add_argument("--data-dir", required=True, type=Path)
    p_res.add_argument("--allow-no-manifest", action="store_true", help="Allow legacy backup without manifest.json")

    args = parser.parse_args()
    if args.cmd == "backup":
        return do_backup(args.data_dir, args.out_dir, best_effort=args.best_effort)
    if args.cmd == "verify":
        return do_verify(args.backup_dir, allow_no_manifest=args.allow_no_manifest)
    return do_restore(args.backup_dir, args.data_dir, allow_no_manifest=args.allow_no_manifest)


if __name__ == "__main__":
    raise SystemExit(main())
